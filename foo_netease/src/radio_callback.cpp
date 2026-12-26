#include "stdafx.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>

#include "component_log.h"
#include "cover_cache.h"
#include "netease_data.h"
#include "scrobble.h"
#include "core/meta_cache.h"

// 漫游电台的自动续播。
//
// 网易云的 /radio/get 一次只给 3 首，而漫游应该是无限的。这里监听播放事件：
//  · 播到"网易云漫游"列表里的**最后一首**时，提前取下一批接上（无缝，不断播）；
//  · 整张列表放完了（EOF）则兜底续一批并继续播。
// 具体写入播放列表的逻辑在 netease_data::fm_*（会保留正在播放的那首、删掉已播过的）。

namespace {

// ---- 账号「最近播放」同步：跟踪当前这首的播放/暂停/时长 ----

struct PlaySession {
	bool active = false;
	bool started = false;
	bool paused = false;
	int64_t id = 0;
	std::string level;
	int bitrate = 320;
	int64_t duration = 0;
	uint64_t start_tick = 0;
	uint64_t pause_mark = 0;
	uint64_t paused_ms = 0;
	int64_t last_position = 0;
};

PlaySession g_sess;

uint64_t tick_ms() { return static_cast<uint64_t>(GetTickCount64()); }

std::string level_from_query(const char * query) {
	if (!query) return std::string("exhigh");
	const std::string q(query);
	const size_t pos = q.find("level=");
	if (pos == std::string::npos) return std::string("exhigh");
	const size_t end = q.find('&', pos + 6);
	const std::string v = q.substr(pos + 6, end == std::string::npos ? std::string::npos : end - pos - 6);
	return v.empty() ? std::string("exhigh") : v;
}

int bitrate_for_level(const std::string & level) {
	if (level == "standard") return 128;
	if (level == "higher") return 192;
	if (level == "exhigh") return 320;
	if (level == "lossless") return 999;
	if (level == "hires") return 1999;
	if (level == "jyeffect" || level == "sky" || level == "jymaster") return 999;
	return 320;
}

void begin_play_session(int64_t id, const std::string & level, int64_t duration) {
	g_sess = PlaySession();
	g_sess.active = true;
	g_sess.id = id;
	g_sess.level = level;
	g_sess.bitrate = bitrate_for_level(level);
	g_sess.duration = duration;
	g_sess.start_tick = tick_ms();
}

void finish_play_session(bool natural_end) {
	if (!g_sess.active) return;
	if (g_sess.started) {
		const uint64_t now = tick_ms();
		const uint64_t elapsed = now > g_sess.start_tick ? now - g_sess.start_tick : 0;
		uint64_t paused = g_sess.paused_ms;
		if (g_sess.paused && now > g_sess.pause_mark) paused += now - g_sess.pause_mark;
		int64_t played = (elapsed > paused) ? static_cast<int64_t>((elapsed - paused) / 1000) : 0;
		if (played < 1) played = g_sess.last_position;
		if (played < 0) played = 0;
		netease_scrobble::report_played(g_sess.id, g_sess.level, g_sess.bitrate, g_sess.duration,
			played, natural_end ? "playend" : "ui");
	}
	g_sess = PlaySession();
}

class fm_radio_callback : public play_callback_static {
public:
	unsigned get_flags() override {
		return flag_on_playback_new_track | flag_on_playback_stop |
			flag_on_playback_pause | flag_on_playback_time;
	}

	void on_playback_new_track(metadb_handle_ptr p_track) override {
		finish_play_session(false);   // 切歌：上一首若还没收尾，先按「用户切走」上报 _pld
		// 在主线程把"正在播放"的路径记下来，给封面回退（它在别的线程）读。
		if (p_track.is_valid()) {
			const char * path = p_track->get_path();
			netease_data::set_now_playing_path(path ? path : "");
			// 换音质重开的：跳回换之前的进度，否则会从 0 重放。
			//
			// 注意：**不能在这里直接 seek**。on_playback_new_track 本身就是播放核心
			// 的回调，此时重入 playback_seek 会崩（实测 failure_00000008：
			// app_mainloop=>main_thread_callback::callback_run=>on_playback_new_track）。
			// fb2k::inMainThread 一定是排队投递（会内联的是 inMainThread2），
			// 等这次回调退出去、播放核心状态稳定了再跳。
			if (path) {
				const double resume = netease_data::take_resume_position(path);
				if (resume > 0.5) {
					fb2k::inMainThread([resume] {
						auto pc = playback_control::get();
						if (!pc.is_valid()) return;
						pc->playback_seek(resume);
						netease_log::write("foo_netease: 换音质后接着播 —— 跳回 " +
							std::to_string(static_cast<int>(resume)) + " 秒");
					});
				}
			}
			// 立刻后台预取封面：切歌会取消未完成的封面请求，不预取的话
			// 封面就会停在旧图上（"切歌时封面不切换"）。
			const char prefix[] = "netease://song/";
			const bool is_netease = path && std::strncmp(path, prefix, sizeof(prefix) - 1) == 0;
			// 本地文件（无 scheme，或 file://）。带别的 scheme 的伪路径（unpack:// 等）不记，
			// 因为那种路径存下来也播不了。
			// 注意长度用 sizeof - 1："file://" 是 7 个字符，写成 8 会把结尾的 \0 也拿去比，
			// 于是 "file:///D:..."（第 8 个字符是 /）永远匹配不上。
			const char file_prefix[] = "file://";
			const bool is_local_file = path && *path &&
				(std::strstr(path, "://") == nullptr ||
					std::strncmp(path, file_prefix, sizeof(file_prefix) - 1) == 0);
			if (is_netease) {
				const int64_t id = std::strtoll(path + sizeof(prefix) - 1, nullptr, 10);
				// 断网时没缓存的歌由 input 用占位静音代替：不要记最近播放、不要建账号同步会话。
				if (id > 0 && !netease_data::take_silent_skip(id)) {
					netease_cover::prefetch_async(id);
					// 本机播放记录：服务端不认 foobar2000 的播放，自己记一份。
					netease_data::recent_local_add(id);
					// 账号最近播放同步：记下这一首的档位/时长，真正出声 >=1s 再发 _plv。
					const char * q = std::strchr(path, '?');
					const std::string level = level_from_query(q ? q + 1 : nullptr);
					double len = p_track->get_length();
					int64_t duration = len > 0 ? static_cast<int64_t>(len + 0.5) : 0;
					if (duration <= 0) {
						netease::TrackInfo cached;
						if (netease::MetaCache::instance().get(id, cached) && cached.duration_ms > 0) {
							duration = cached.duration_ms / 1000;
						}
					}
					begin_play_session(id, level, duration);
				}
			} else if (is_local_file) {
				// 只有 foobar2000 认得的音频文件才记：用户把 .fb2k-component / .txt 之类
				// 拖进来时 foobar 也会走一次「载入信息」，那些不该算播放记录。
				service_ptr_t<input_entry> audio_entry;
				const bool is_audio = input_entry::g_find_service_by_path(audio_entry, path) &&
					audio_entry.is_valid();
				if (!is_audio) return;
				// 本机播放记录：本地文件也记一份，不然「最近播放」里永远看不到它们。
				// 这时候标签是热的（刚读过），从 metadb 缓存里取即可，不再读盘。
				file_info_impl info;
				p_track->get_info(info);
				auto meta = [&info](const char * key) {
					const char * v = info.meta_get(key, 0);
					return v ? std::string(v) : std::string();
				};
				const double length = info.get_length();
				netease_data::recent_local_add_file(path, meta("title"), meta("artist"),
					meta("album"), length > 0 ? static_cast<int64_t>(length * 1000.0) : 0);
				netease_log::write("foo_netease: 本机播放记录（本地文件）—— " + std::string(path));
			}
		} else {
			netease_data::set_now_playing_path(std::string());
		}
		// 切歌时先推一次重绘（让元素至少有机会重新取图）；
		// 封面预取完成之后还会再推一次（那次才是决定性的，见 prefetch_async）。
		netease_cover::nudge_ui_repaint();
		netease_data::follow_playing_deferred();
		netease_data::fm_radio_maybe_extend(p_track);
	}

	void on_playback_stop(play_control::t_stop_reason p_reason) override {
		// 自然播完 -> playend；用户切歌/停止 -> ui。
		finish_play_session(p_reason == play_control::stop_reason_eof);
		netease_data::set_now_playing_path(std::string());
		// 无音源的曲目：打开失败一次就自动跳到下一首，不要让播放停在那儿。
		// 连跳 5 首都失败就停下，避免整张列表全是无版权时疯狂翻页。
		if (netease_data::take_open_failed()) {
			static std::atomic<int> skipped{ 0 };
			if (skipped.fetch_add(1) < 5) {
				netease_log::write("foo_netease: 无音源，自动跳过（第 " +
					std::to_string(skipped.load()) + " 首）");
				// 不能在播放回调里直接 start，排到主线程队列。
				fb2k::inMainThread([] {
					playback_control::get()->start(playback_control::track_command_next, false);
				});
			}
		}
		if (p_reason == play_control::stop_reason_eof) {
			netease_data::fm_radio_on_eof();
		}
	}

	// 其余事件不关心（get_flags 里也没要），但仍需实现。
	void on_playback_starting(play_control::t_track_command, bool) override {}
	void on_playback_seek(double) override {}

	void on_playback_pause(bool paused) override {
		if (!g_sess.active) return;
		const uint64_t now = tick_ms();
		if (paused) {
			if (!g_sess.paused) { g_sess.paused = true; g_sess.pause_mark = now; }
		} else if (g_sess.paused) {
			if (now > g_sess.pause_mark) g_sess.paused_ms += now - g_sess.pause_mark;
			g_sess.paused = false;
			g_sess.pause_mark = 0;
		}
	}

	void on_playback_edited(metadb_handle_ptr) override {}
	void on_playback_dynamic_info(const file_info &) override {}
	void on_playback_dynamic_info_track(const file_info &) override {}

	void on_playback_time(double t) override {
		if (!g_sess.active) return;
		if (t > g_sess.last_position) g_sess.last_position = static_cast<int64_t>(t);
		if (!g_sess.started && t >= 1.0) {
			g_sess.started = true;   // 真正出声满 1 秒才算一次播放；结束/切走时再上报
		}
	}
	void on_volume_change(float) override {}
};

play_callback_static_factory_t<fm_radio_callback> g_fm_radio_callback;



} // namespace

namespace netease_playback {

// 退出 foobar2000 前调用：如果正在播放或暂停，把当前这首补报一次（end=ui），并等发送队列完成。
void flush_on_quit(int timeout_ms) {
	finish_play_session(false);
	netease_scrobble::wait_idle(timeout_ms);
}

} // namespace netease_playback

