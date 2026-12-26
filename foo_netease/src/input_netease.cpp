#include "stdafx.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <cctype>
#include <string>
#include <atomic>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>
#include <wininet.h>

#include "component_log.h"
#include "core/api.h"
#include "core/http.h"
#include "core/meta_cache.h"
#include "cover_cache.h"
#include "http_file.h"
#include "lyric_store.h"
#include "netease_data.h"
#include "song_cache.h"
#include "session.h"
#include "win_utf8.h"

// 输入组件：接管 netease:// 路径。
//
// 依据：
//  · input_entry::is_our_path(p_full_path, p_extension) 拿到的是**完整路径**
//    （sdk/foobar2000/SDK/input.h:242），所以按前缀认领即可，不需要伪扩展名；
//  · 实现类的静态函数由 input_entry_impl_t 转发（input_impl.h:452-453）；
//  · 注册用 input_singletrack_factory_t<T>（input_impl.h:517-519）；
//  · 委托给内置 HTTP 输入用 input_entry::g_open_for_decoding（input.h:283）。
//
// 播放策略：我们不自己解码，但**自己拉流**。open() 里把 netease:// 解析成带时效签名的
// CDN 直链，然后用我们自己的 HTTP 客户端把它包成一个 SDK file 对象，作为 p_filehint
// 交给 foobar2000 的输入系统去解码和 seek。
//
// 为什么不直接把直链交给内置 HTTP 输入：实测云盘 / Hi-Res 曲目走内置那条路会报
// 「不支持的格式或文件损坏」，而我们自己发请求能 100% 正确拿到数据（见 http_file.h）。
// 这样一来请求头、URL 编码、超时、Range、abort 全部在我们手里。

namespace {

#pragma comment(lib, "wininet.lib")

// 系统层面是否有网络连接（网卡禁用/拔网线/Wi-Fi 断开时会返回 false）。
bool system_online() {
	if (std::getenv("FOO_NETEASE_FORCE_OFFLINE")) return false;   // 测试/调试：强制按断网处理
	DWORD flags = 0;
	return ::InternetGetConnectedState(&flags, 0) != FALSE;
}

// 技术信息（采样率 / 声道 / 位深 / 码率）只有解码器知道，而 get_info() 有两种场景：
//   · 播放中：m_decoder 有效，可以直接问解码器；
//   · 只读元数据（播放列表加载、歌词到位后的强制重读）：**没有解码器**，
//     这时如果什么都不写，就会把状态栏左下角的 kbps/Hz 冲成问号。
// 所以播放中学到的技术信息留一份缓存，以后任何一次 get_info 都把它带上。
struct TechInfo {
	int samplerate = 0;
	int channels = 0;
	int bits = 0;
	int bitrate = 0;
	std::string codec;      // 「格式」列看的就是它（FLAC / MP3 …）
	std::string encoding;
};

std::mutex g_tech_mutex;
std::unordered_map<int64_t, TechInfo> g_tech_by_id;
std::set<std::string> g_tech_refreshed_paths;

void store_tech(int64_t id, const file_info & tech) {
	if (id <= 0) return;
	auto to_int = [&tech](const char * name) -> int {
		const char * v = tech.info_get(name);
		return (v && *v) ? std::atoi(v) : 0;
	};
	TechInfo t;
	t.samplerate = to_int("samplerate");
	t.channels = to_int("channels");
	t.bits = to_int("bitspersample");
	t.bitrate = to_int("bitrate");
	auto to_str = [&tech](const char * name) -> std::string {
		const char * v = tech.info_get(name);
		return (v && *v) ? std::string(v) : std::string();
	};
	t.codec = to_str("codec");
	t.encoding = to_str("encoding");
	if (t.samplerate <= 0 && t.bitrate <= 0 && t.codec.empty() && t.encoding.empty()) return;
	std::lock_guard<std::mutex> lock(g_tech_mutex);
	TechInfo & slot = g_tech_by_id[id];
	// 只补空的：解码器给的值优先
	if (slot.codec.empty()) slot.codec = t.codec;
	if (slot.encoding.empty()) slot.encoding = t.encoding;
	if (t.samplerate > 0) slot.samplerate = t.samplerate;
	if (t.channels > 0) slot.channels = t.channels;
	if (t.bits > 0) slot.bits = t.bits;
	if (t.bitrate > 0) slot.bitrate = t.bitrate;
}

// 解码前我们就知道实际格式（解析直链时响应里的 type），
// 万一解码器不报 codec，用它兜底 —— 「格式」列就不会是问号。
void store_codec_fallback(int64_t id, const std::string & fmt) {
	if (id <= 0 || fmt.empty()) return;
	std::string up;
	for (char c : fmt) up += static_cast<char>(::toupper(static_cast<unsigned char>(c)));
	std::lock_guard<std::mutex> lock(g_tech_mutex);
	TechInfo & slot = g_tech_by_id[id];
	if (slot.codec.empty()) slot.codec = up;
}

// 把缓存里的技术字段补进这次的 file_info（只补缺失的，绝不覆盖解码器的实时值）。
bool apply_cached_tech(int64_t id, file_info & info) {
	TechInfo t;
	{
		std::lock_guard<std::mutex> lock(g_tech_mutex);
		auto it = g_tech_by_id.find(id);
		if (it == g_tech_by_id.end()) return false;
		t = it->second;
	}
	int filled = 0;
	auto set_if_missing = [&info, &filled](const char * name, int value) {
		if (value <= 0) return;
		const char * cur = info.info_get(name);
		if (cur && *cur) return;
		info.info_set(name, std::to_string(value).c_str());
		++filled;
	};
	set_if_missing("samplerate", t.samplerate);
	set_if_missing("channels", t.channels);
	set_if_missing("bitspersample", t.bits);
	set_if_missing("bitrate", t.bitrate);

	auto set_str_if_missing = [&info, &filled](const char * name, const std::string & value) {
		if (value.empty()) return;
		const char * cur = info.info_get(name);
		if (cur && *cur) return;
		info.info_set(name, value.c_str());
		++filled;
	};
	set_str_if_missing("codec", t.codec);
	set_str_if_missing("encoding", t.encoding);

	if (filled > 0) {
		static std::atomic<int> logged{ 0 };
		if (logged.fetch_add(1) < 5) {
			netease_log::write("foo_netease [input] 只读元数据：用缓存补上技术信息 id=" +
				std::to_string(id) + " codec=" + (t.codec.empty() ? "?" : t.codec) +
				" samplerate=" + std::to_string(t.samplerate) +
				" bits=" + std::to_string(t.bits) + " bitrate=" + std::to_string(t.bitrate) +
				"（不补的话状态栏/格式列就是问号）");
		}
	}
	return true;
}

// 第一次学到技术信息后，让 metadb 把这一条重读一次。重读本身走"只读元数据"实例，
// 但技术信息已经进了缓存，所以状态栏立刻就能拿到。每条路径只补一次。
void refresh_info_deferred(const std::string & path) {
	{
		std::lock_guard<std::mutex> lock(g_tech_mutex);
		if (!g_tech_refreshed_paths.insert(path).second) return;
	}
	fb2k::splitTask([path] {
		fb2k::inMainThread([path] {
			metadb_handle_list handles;
			handles.add_item(metadb::get()->handle_create(path.c_str(), 0));
			auto io = metadb_io_v2::get();
			if (io.is_valid()) {
				io->load_info_async(handles, metadb_io::load_info_force, nullptr,
					metadb_io_v2::op_flag_silent | metadb_io_v2::op_flag_background, nullptr);
			}
		});
	});
}

const char * kPathPrefix = "netease://song/";


// 解析 netease://song/<id>[?level=<档位>]
bool parse_song_path(const char * path, int64_t & id, std::string & level, int64_t & playlist_no) {
	id = 0;
	level.clear();
	playlist_no = 0;
	if (!path) return false;
	const size_t prefix_len = std::strlen(kPathPrefix);
	if (std::strncmp(path, kPathPrefix, prefix_len) != 0) return false;

	const char * rest = path + prefix_len;
	const char * query = std::strchr(rest, '?');
	const size_t id_len = query ? static_cast<size_t>(query - rest) : std::strlen(rest);
	if (id_len == 0) return false;

	const std::string id_text(rest, id_len);
	id = std::strtoll(id_text.c_str(), nullptr, 10);
	if (id <= 0) return false;

	// 解析查询串。no 是"在源歌单里排第几"——它写进路径而不是写进按 id 共享的缓存，
	// 因为同一首歌在不同歌单里的序号不同；放进路径才能跟播放列表条目一一对应，
	// 本地按标题排序也不会改动它（这正是用户要的"绑定在歌曲上"）。
	if (query) {
		const char * level_pos = std::strstr(query, "level=");
		if (level_pos) {
			const char * value = level_pos + 6;
			const char * end = std::strchr(value, '&');
			level.assign(value, end ? static_cast<size_t>(end - value) : std::strlen(value));
		}
		const char * no_pos = std::strstr(query, "no=");
		if (no_pos) {
			playlist_no = std::strtoll(no_pos + 3, nullptr, 10);
		}
	}
	return true;
}

// 取一个"以当前登录身份"构造的 API 对象。
void make_api(netease::CookieJar & jar, std::unique_ptr<netease::NeteaseApi> & holder,
	abort_callback & abort) {
	jar.deserialize(netease::Session::instance().cookie_header());
	holder = std::make_unique<netease::NeteaseApi>(jar, 20000);
	// 把 foobar2000 的 abort_callback 接到我们的 HTTP 层：
	// 用户取消播放时，正在进行的请求会在下一个数据块前中断，而不是等满 20 秒超时。
	holder->set_abort([&abort] { return abort.is_aborting(); });
}

// 从音频文件头里读出**精确**时长（毫秒）。返回 0 表示认不出这种格式。
// 只在接口给的 dt 是 0 时才用，所以只覆盖最常见的两种：FLAC 和 MP4/M4A。
int64_t probe_duration_ms(const unsigned char * p, size_t n) {
	if (!p || n < 16) return 0;
	// ---- FLAC：fLaC + STREAMINFO（采样率 20 位 + 总采样数 36 位）----
	if (n >= 42 && std::memcmp(p, "fLaC", 4) == 0) {
		const unsigned char * si = p + 8;   // 跳过 4 字节块头（类型 + 长度）
		const uint32_t sr = (static_cast<uint32_t>(si[10]) << 12) |
			(static_cast<uint32_t>(si[11]) << 4) | (si[12] >> 4);
		const uint64_t total = (static_cast<uint64_t>(si[13] & 0x0F) << 32) |
			(static_cast<uint64_t>(si[14]) << 24) | (static_cast<uint64_t>(si[15]) << 16) |
			(static_cast<uint64_t>(si[16]) << 8) | static_cast<uint64_t>(si[17]);
		if (sr > 0 && total > 0) {
			return static_cast<int64_t>(total * 1000ULL / sr);
		}
	}
	// ---- MP4 / M4A：moov/mvhd 里的 timescale 与 duration ----
	for (size_t i = 0; i + 32 < n; ++i) {
		if (std::memcmp(p + i, "mvhd", 4) != 0) continue;
		const unsigned char * b = p + i + 4;
		if (b[0] == 1 && i + 40 < n) {
			// version 1：creation(8) modification(8) timescale(4) duration(8)
			const uint32_t ts = (static_cast<uint32_t>(b[20]) << 24) |
				(static_cast<uint32_t>(b[21]) << 16) | (static_cast<uint32_t>(b[22]) << 8) | b[23];
			const uint64_t dur = (static_cast<uint64_t>(b[24]) << 56) |
				(static_cast<uint64_t>(b[25]) << 48) | (static_cast<uint64_t>(b[26]) << 40) |
				(static_cast<uint64_t>(b[27]) << 32) | (static_cast<uint64_t>(b[28]) << 24) |
				(static_cast<uint64_t>(b[29]) << 16) | (static_cast<uint64_t>(b[30]) << 8) | b[31];
			if (ts > 0 && dur > 0) {
				return static_cast<int64_t>(dur * 1000ULL / ts);
			}
		} else {
			// version 0：creation(4) modification(4) timescale(4) duration(4)
			const uint32_t ts = (static_cast<uint32_t>(b[12]) << 24) |
				(static_cast<uint32_t>(b[13]) << 16) | (static_cast<uint32_t>(b[14]) << 8) | b[15];
			const uint32_t dur = (static_cast<uint32_t>(b[16]) << 24) |
				(static_cast<uint32_t>(b[17]) << 16) | (static_cast<uint32_t>(b[18]) << 8) | b[19];
			if (ts > 0 && dur > 0) {
				return static_cast<int64_t>(static_cast<uint64_t>(dur) * 1000ULL / ts);
			}
		}
		break;
	}
	return 0;
}
// 把响应里的 type 字段（"flac"/"mp3"/"FLAC"…）归一化成扩展名。
std::string normalize_extension(const std::string & type) {
	std::string ext;
	for (char c : type) {
		if (c >= 'a' && c <= 'z') ext += c;
		else if (c >= 'A' && c <= 'Z') ext += static_cast<char>(c - 'A' + 'a');
		else if (c >= '0' && c <= '9') ext += c;
	}
	return ext;
}

// 去掉 URL 的查询串。框架按路径末尾的扩展名认格式，查询串（vuutv 签名里含 + / =）
// 会把扩展名弄脏，所以选解码器时用干净的路径。
std::string strip_query(const std::string & url) {
	const size_t q = url.find('?');
	return q == std::string::npos ? url : url.substr(0, q);
}

// ---- 断网乱序（shuffle）时「优先播没放过的缓存歌」 ----
// foobar 没公开“按乱序取下一项”的接口，这里自己记离线期间放过的缓存歌：
// 乱序模式下优先从还没放过的缓存歌里随机挑一首；全都放过一轮后再清空重新来。
std::mutex g_offline_used_mutex;
std::set<int64_t> g_offline_used_ids;

void note_offline_cached_played(int64_t id) {
	if (id <= 0) return;
	std::lock_guard<std::mutex> lock(g_offline_used_mutex);
	g_offline_used_ids.insert(id);
}

void clear_offline_played() {
	std::lock_guard<std::mutex> lock(g_offline_used_mutex);
	g_offline_used_ids.clear();
}

// 当前播放顺序是不是乱序/随机（中文 / 英文界面）。
bool playback_order_is_shuffle(playlist_manager & pm) {
	if (std::getenv("FOO_NETEASE_TEST_SHUFFLE")) return true;   // 测试/调试：强制按乱序处理
	try {
		const t_size idx = pm.playback_order_get_active();
		const char * nm = pm.playback_order_get_name(idx);
		if (!nm) return false;
		const std::string s(nm);
		if (s.find("乱序") != std::string::npos || s.find("随机") != std::string::npos) return true;
		std::string low(s);
		for (char & c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return low.find("shuffle") != std::string::npos || low.find("random") != std::string::npos;
	} catch (...) {
		return false;
	}
}

// 断网时没缓存的歌已经用占位静音让这次「打开」成功（所以 foobar 不弹错误框）。
// 这里在主线程直接跳到当前播放列表里下一首「离线能播」的歌（已下载本地文件，或任意音质有缓存，
// 用已缓存歌曲索引判断），从当前这首往后找、到末尾绕回开头；整张列表都没有才停止播放。
// 这样不用让 foobar 一首首打开占位歌（切换太快会把 ESLyric 等插件搞崩）。
void schedule_offline_jump(int64_t failed_id) {
	fb2k::inMainThread([failed_id] {
		auto pc = playback_control::get();
		auto pm = playlist_manager::get();
		if (!pc.is_valid() || !pm.is_valid()) return;

		// 用户已经切到别的歌了就别干预。
		metadb_handle_ptr now;
		pc->get_now_playing(now);
		bool same = true;
		if (now.is_valid()) {
			int64_t nid = 0;
			std::string lvl;
			int64_t no = 0;
			if (parse_song_path(now->get_path(), nid, lvl, no)) same = (nid == failed_id);
			else same = false;
		}
		if (!same) return;

		const t_size active = pm->get_active_playlist();
		if (active == pfc::infinite_size) {
			netease_log::write("foo_netease: 断网且没有活动播放列表，停止播放 id=" + std::to_string(failed_id));
			pc->stop();
			return;
		}
		const t_size count = pm->playlist_get_item_count(active);
		t_size cur = pfc::infinite_size;
		if (now.is_valid()) {
			for (t_size i = 0; i < count; ++i) {
				if (pm->playlist_get_item_handle(active, i) == now) { cur = i; break; }
			}
		}
		if (cur == pfc::infinite_size) {
			for (t_size i = 0; i < count; ++i) {
				metadb_handle_ptr h = pm->playlist_get_item_handle(active, i);
				if (!h.is_valid()) continue;
				int64_t nid = 0;
				std::string lvl;
				int64_t no = 0;
				if (parse_song_path(h->get_path(), nid, lvl, no) && nid == failed_id) { cur = i; break; }
			}
		}
		if (cur == pfc::infinite_size) {
			netease_log::write("foo_netease: 断网失败，但当前播放列表里找不到失败的那一项，停止播放 id=" +
				std::to_string(failed_id));
			pc->stop();
			return;
		}

		// 收集当前播放列表里所有「离线能播」的项（已下载本地文件，或任意音质有缓存）。
		std::vector<std::pair<t_size, int64_t>> playable;
		for (t_size i = 0; i < count; ++i) {
			metadb_handle_ptr h = pm->playlist_get_item_handle(active, i);
			if (!h.is_valid()) continue;
			int64_t id = 0;
			std::string lvl;
			int64_t no = 0;
			if (!parse_song_path(h->get_path(), id, lvl, no) || id <= 0 || id == failed_id) continue;
			bool ok = netease_cache::is_cached_song(id);
			if (!ok) {
				std::string local_path;
				ok = netease_data::local_file_for(id, local_path);
			}
			if (ok) playable.emplace_back(i, id);
		}
		if (playable.empty()) {
			netease_log::write("foo_netease: 断网且当前播放列表没有可离线播放的歌曲，停止播放 id=" +
				std::to_string(failed_id));
			pc->stop();
			return;
		}

		t_size target = pfc::infinite_size;
		int64_t target_id = 0;
		if (playback_order_is_shuffle(*pm)) {
			// 乱序：优先还没有放过的缓存歌；都放过一轮了再清空重新来。
			std::vector<const std::pair<t_size, int64_t> *> fresh;
			{
				std::lock_guard<std::mutex> lock(g_offline_used_mutex);
				for (const auto & c : playable) {
					if (g_offline_used_ids.count(c.second) == 0) fresh.push_back(&c);
				}
				if (fresh.empty()) {
					g_offline_used_ids.clear();
					for (const auto & c : playable) fresh.push_back(&c);
				}
				if (!fresh.empty()) {
					static std::mt19937 rng(static_cast<uint32_t>(::GetTickCount64() ^
						static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&g_offline_used_mutex))));
					const size_t pick = rng() % fresh.size();
					target = fresh[pick]->first;
					target_id = fresh[pick]->second;
					g_offline_used_ids.insert(target_id);
				}
			}
			if (target != pfc::infinite_size) {
				netease_log::write("foo_netease: 断网（乱序），改播当前播放列表里没放过的已缓存歌曲 id=" +
					std::to_string(target_id));
			}
		} else {
			// 顺序：从当前这首往后找、到末尾绕回开头。
			for (t_size step = 1; step < count && target == pfc::infinite_size; ++step) {
				const t_size idx = (cur + step) % count;
				for (const auto & c : playable) {
					if (c.first == idx) { target = idx; target_id = c.second; break; }
				}
			}
			if (target != pfc::infinite_size) {
				netease_log::write("foo_netease: 断网，自动跳过没缓存的歌，改播当前播放列表里已缓存的 id=" +
					std::to_string(target_id));
			}
		}
		if (target == pfc::infinite_size) {
			netease_log::write("foo_netease: 断网且当前播放列表没有可离线播放的歌曲，停止播放 id=" +
				std::to_string(failed_id));
			pc->stop();
			return;
		}
		pm->playlist_set_focus_item(active, target);
		pm->activeplaylist_execute_default_action(target);
	});
}

// 写一个短的静音 WAV（8kHz / 8bit / 单声道 2 秒），断网时用来占位跳过没缓存的歌。
std::string ensure_silent_wav() {
	const std::string dir = netease_cache::root_dir();
	if (dir.empty()) return std::string();
	const std::string path = dir + "\\silence_skip.wav";
	const uint32_t rate = 8000;
	const uint32_t data_bytes = rate * 2;   // 2 秒（给主线程留出直接跳到目标歌曲的时间）
	std::error_code ec;
	const std::filesystem::path wav_path(netease::to_wide(path));
	if (std::filesystem::exists(wav_path, ec) && !ec) {
		std::error_code szec;
		const auto sz = std::filesystem::file_size(wav_path, szec);
		if (!szec && sz == static_cast<uintmax_t>(44 + data_bytes)) return path;   // 已是新版占位文件
	}
	std::filesystem::create_directories(std::filesystem::path(netease::to_wide(dir)), ec);
	std::string wav;
	auto u16 = [&wav](uint16_t v) {
		wav.push_back(static_cast<char>(v & 0xff));
		wav.push_back(static_cast<char>((v >> 8) & 0xff));
	};
	auto u32 = [&wav](uint32_t v) {
		for (int i = 0; i < 4; ++i) wav.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
	};
	wav += "RIFF"; u32(36 + data_bytes); wav += "WAVE";
	wav += "fmt "; u32(16); u16(1); u16(1); u32(rate); u32(rate); u16(1); u16(8);
	wav += "data"; u32(data_bytes); wav.append(data_bytes, static_cast<char>(0x80));   // 8bit PCM 静音 = 128
	std::ofstream out(std::filesystem::path(netease::to_wide(path)), std::ios::binary | std::ios::trunc);
	if (!out) return std::string();
	out.write(wav.data(), static_cast<std::streamsize>(wav.size()));
	return out ? path : std::string();
}

// 解析 CDN 直链。失败时把原因写进 error 并写日志——因为最终会被 foobar2000
// 显示成"无法打开"，用户需要能看出到底是无版权、要会员还是网络问题。
bool resolve_cdn_url(int64_t id, const std::string & level_hint, std::string & url,
	std::string & out_type, std::string & error, abort_callback & abort,
	std::string * out_level = nullptr, bool * out_trial = nullptr,
	bool * out_network_failure = nullptr) {
	// 断网时快速失败：不去等网络超时，也不标「无音源」（已下载/已缓存的歌不受影响）。
	if (!system_online()) {
		if (out_network_failure) *out_network_failure = true;
		out_type.clear();
		error = "网络不可用（断网），无法解析播放直链；已下载/已缓存的歌曲仍可播放";
		netease_log::write("foo_netease: 直链解析失败（断网）id=" + std::to_string(id) + " —— " + error);
		return false;
	}
	netease::CookieJar jar;
	std::unique_ptr<netease::NeteaseApi> holder;
	make_api(jar, holder, abort);

	const std::string level = level_hint.empty() ? netease::Session::instance().quality() : level_hint;
	netease::SongUrlInfo info = holder->song_url_with_fallback(id, level);
	if (!info.url.empty()) {
		clear_offline_played();
		url = info.url;
		out_type = info.type;
		if (out_level) *out_level = info.level;
		if (out_trial) *out_trial = info.has_free_trial;
		// 直链带时效签名，把有效期记下来便于排查（实测 expi=1200 秒）。
		netease_log::write("foo_netease: 直链解析成功 id=" + std::to_string(id) +
			" 档位=" + info.level + " 码率=" + std::to_string(info.br) +
			" 格式=" + info.type + " fee=" + std::to_string(info.fee) +
			" 有效期=" + std::to_string(info.expi) + "s" +
			(info.has_free_trial ? "（仅试听片段）" : ""));
		// 完整 URL 都记下来：出现「解析成功但解码失败」时必须能拿它去实测。
		// 这是本地日志，且直链 20 分钟就失效，留存风险可接受。
		netease_log::write("foo_netease:   直链 = " + info.url);
		return true;
	}

	// 网络层失败（连不上/超时）：不是「无音源」，也不能触发自动跳歌（否则断网时会一直换歌卡住）。
	// 顺手清掉之前可能因断网被误标的无音源标记。
	if (info.network_error) {
		if (out_network_failure) *out_network_failure = true;
		netease_data::clear_no_source(id);
		out_type.clear();
		error = "网络不可用，无法解析播放直链：" +
			(info.error.empty() ? std::string("网络错误") : info.error);
		netease_log::write("foo_netease: 直链解析失败（网络错误，不标无音源）id=" +
			std::to_string(id) + " —— " + info.error);
		return false;
	}

	// 记成「无音源」：get_info 会给它挂 %netease_nosource%，播放时也会自动跳过。
	netease_data::note_no_source(id);
	netease_data::note_open_failed();
	error = info.error.empty() ? "拿不到播放直链" : info.error;
	out_type.clear();
	if (info.has_free_trial) {
		error = "该曲目当前只能试听片段（未登录或不是会员）";
	}
	netease_log::write("foo_netease: 直链解析失败 id=" + std::to_string(id) + " —— " + error);
	return false;
}

// 诊断计数：只在日志里打出前若干次调用，避免刷屏。
std::atomic<int> g_get_info_calls{ 0 };
std::atomic<int> g_open_calls{ 0 };

class netease_input : public input_stubs {
public:
	// input_singletrack_impl 列出的必须实现项（见 sdk/foobar2000/SDK/input_impl.h:125-181）
	void open(service_ptr_t<file> p_filehint, const char * p_path, t_input_open_reason p_reason,
		abort_callback & p_abort) {
		(void)p_filehint;
		if (p_reason == input_open_info_write) throw exception_tagging_unsupported();

		int64_t id = 0;
		std::string level;
		int64_t playlist_no = 0;
		if (!parse_song_path(p_path, id, level, playlist_no)) {
			throw exception_io_data("不是有效的 netease://song/<id> 路径");
		}
		m_id = id;
		m_level = level;
		m_playlist_no = playlist_no;
		m_path = p_path;

		if (const int n = g_open_calls.fetch_add(1); n < 6) {
			netease_log::write("foo_netease [input] open #" + std::to_string(n) + " 原因=" +
				std::to_string(static_cast<int>(p_reason)) + " path=" + (p_path ? p_path : "(null)") +
				" 解析出的 id=" + std::to_string(id));
		}

		if (p_reason == input_open_decode) {
			// 已经下载过这首：直接播本地文件 —— 省流量、能瞬间 seek，音质也和当初下载时一致。
			// 文件被删掉时 local_file_for() 会顺手把索引清掉，这里自然回落到下面的在线流。
			std::string local_path;
			if (netease_data::local_file_for(id, local_path)) {
				try {
					service_ptr_t<file> local_file;
					filesystem::g_open(local_file, local_path.c_str(), filesystem::open_mode_read, p_abort);
					input_entry::g_open_for_decoding(m_decoder, local_file, local_path.c_str(), p_abort);
					netease_log::write("foo_netease [input] 播放本地文件 id=" + std::to_string(id) +
						" → " + local_path);
					if (!system_online()) note_offline_cached_played(id);
					netease_data::set_now_playing_path(std::string(m_path.c_str()));
					netease_cover::prefetch_async(id);
					netease_lyric::ensure_async(id, std::string(m_path));
					return;
				} catch (const std::exception & ex) {
					netease_log::write(std::string("foo_netease [input] 本地文件打不开，回退在线：") + ex.what());
				}
			}

			// ---- 本地歌曲缓存（issue #4）----
			// 按「歌曲 ID + 音质」找：命中就直接读缓存文件，不再请求直链、不再拉流。
			const std::string want_level = level.empty()
				? netease::Session::instance().quality() : level;
			auto play_cached = [&](const std::string & cached_path) -> bool {
				if (cached_path.empty()) return false;
				try {
					service_ptr_t<file> cached_file;
					filesystem::g_open(cached_file, cached_path.c_str(),
						filesystem::open_mode_read, p_abort);
					input_entry::g_open_for_decoding(m_decoder, cached_file,
						cached_path.c_str(), p_abort);
					netease_cache::touch(cached_path);   // LRU：更新访问时间
					netease_log::write("foo_netease [input] 命中歌曲缓存 id=" + std::to_string(id) +
						" → " + cached_path);
					if (!system_online()) note_offline_cached_played(id);
					netease_data::set_now_playing_path(std::string(m_path.c_str()));
					netease_cover::prefetch_async(id);
					netease_lyric::ensure_async(id, std::string(m_path));
					return true;
				} catch (const std::exception & ex) {
					// 缓存文件坏了（断电 / 磁盘问题）：删掉它，回退在线流重新拉。
					netease_log::write(std::string("foo_netease [input] 缓存文件不可用，删掉重取：") + ex.what());
					std::error_code ec;
					std::filesystem::remove(std::filesystem::path(netease::to_wide(cached_path)), ec);
					netease_cache::index_refresh();   // 缓存文件没了，更新索引，别再把它当可离线播
					return false;
				}
			};
			const bool cache_enabled = netease::Session::instance().cache_limit_mb() > 0;
			if (cache_enabled && play_cached(netease_cache::find_song(id, want_level))) return;
			std::string url, format_type, error;
			std::string actual_level;
			bool trial = false;
			bool net_fail = false;
			if (!resolve_cdn_url(id, level, url, format_type, error, p_abort,
					&actual_level, &trial, &net_fail)) {
				// 断网 / 网络失败：同音质缓存没命中 → 回退到这首歌已经缓存的其它音质，保证离线也能播。
				// （有网时不会走到这里，仍然坚持同音质在线，不拿其它音质顶替。）
				if (cache_enabled && net_fail) {
					const std::string any_cached = netease_cache::find_song_any(id);
					if (!any_cached.empty()) {
						netease_log::write("foo_netease [input] 网络不可用，改用这首歌已缓存的其它音质 id=" +
							std::to_string(id) + "（路径要求 " + want_level + "）→ " + any_cached);
						if (play_cached(any_cached)) return;
					}
				}
				// 断网/网络失败且这首歌没有可播缓存：不抛错（否则 foobar 会弹「无法打开用于播放的项目」）。
				// 改用一段占位静音让这次打开成功，foobar 会自动跳到播放列表下一首；
				// 下一首有缓存就正常播，整张列表都没缓存时会自动停止播放。
				if (net_fail && open_silent_skip(id, p_abort)) return;
				throw exception_io_data(error.c_str());
			}
			// 解析结果可能降档：再按**实际档位**找一次缓存（之前播过同档位）。
			if (cache_enabled && !actual_level.empty() &&
				play_cached(netease_cache::find_song(id, actual_level))) return;

			// 关键一步：把**我们自己的 file** 作为 p_filehint 传进去，数据就不再走
			// foobar2000 内置的下载路径（那条路在云盘 / Hi-Res 上拿不到数据）。
			netease::CookieJar stream_jar;
			stream_jar.deserialize(netease::Session::instance().cookie_header());
			// 播放的同时顺带把完整音频写进缓存（issue #4）。试听片段不缓存；
			// 缓存上限设成 0 等于关闭缓存。
			std::string cache_target;
			if (!trial && netease::Session::instance().cache_limit_mb() > 0) {
				const std::string use_level = actual_level.empty() ? want_level : actual_level;
				cache_target = netease_cache::song_path(id, use_level, normalize_extension(format_type));
			}
			service_ptr_t<file> stream = cache_target.empty()
				? netease::open_http_stream(url, stream_jar)
				: netease::open_http_stream(url, stream_jar, cache_target);

			// 歌词：播放时后台预取一份，供 %netease_lyric% 与歌词窗口直接读缓存。
			// 只在这里触发（而不是 get_info）——get_info 会被播放列表批量调用，
			// 那样会一次打出上百个歌词请求。
			netease_lyric::ensure_async(id, std::string(m_path));

			// **必须在这里**就记下"正在播放"，不能只在 play_callback 里记：
			// 打开解码器发生在任何 play_callback 通知之前，而封面加载器
			// （另一个 play_callback）可能在我们的回调之前就去要图 ——
			// 那样它拿到的还是上一首的路径，封面就"不会自动切换"，
			// 非要再点一下界面（触发一次重新请求）才更新。
			netease_data::set_now_playing_path(std::string(m_path.c_str()));
			// 封面也在这里就开始预取，比 play_callback 更早。
			netease_cover::prefetch_async(id);
			{
				static std::atomic<int> now_logged{ 0 };
				if (now_logged.fetch_add(1) < 6) {
					netease_log::write("foo_netease [input] 打开解码器：已更新「正在播放」id=" +
						std::to_string(id) + "（封面加载器此时来要图就能拿到新封面）");
				}
			}

			// 但仅仅给 filehint 还不够：**解码器必须按实际格式选**。
			// 实测（2026-10-05）：路径是 http:// 时，框架会落到「foobar2000 MPEG 解码器」
			// ——mp3 正好蒙对，FLAC / 云盘 / Hi-Res 一律解不了，
			// 表现就是"无法打开用于播放的项目(不支持的格式或文件损坏)"。
			// 所以这里按响应里的 type 字段（flac/mp3/…）挑对应的输入组件，直接调用它。
			const std::string clean_url = strip_query(url);
			const std::string ext = normalize_extension(format_type);
			// 记下实际格式（FLAC/MP3/…）：get_info 里当 codec 的兜底值。
			store_codec_fallback(id, format_type);
			service_ptr_t<input_entry> chosen;
			bool chosen_ok = false;
			// 给解码器的“路径”必须带正确扩展名：MP4/M4A 解复用器会看路径扩展名判断格式，
			// 直接传 CDN 直链（没有扩展名）会报「不支持的文件格式」。
			const std::string service_path = ext.empty()
				? std::string("foo_netease_stream.bin")
				: (std::string("foo_netease_stream.") + ext);
			if (!ext.empty()) {
				chosen_ok = input_entry::g_find_service_by_path(chosen, service_path.c_str()) && chosen.is_valid();
			}
			const bool verbose = g_open_calls.load() <= 12;
			bool opened = false;
			std::string last_error = "没有可用的解码器";
			auto reset_stream = [&]() {
				try { stream->reopen(p_abort); } catch (...) {}
			};
			try {
				if (chosen_ok) {
					if (verbose) {
						netease_log::write(std::string("foo_netease [input] 按格式「") + ext +
							"」选定解码器「" + (chosen->get_name_() ? chosen->get_name_() : "?") +
							"」（数据走我们提供的 file）");
					}
					try {
						chosen->open_for_decoding(m_decoder, stream, service_path.c_str(), p_abort);
						opened = true;
					} catch (const std::exception & ex) {
						last_error = ex.what();
						netease_log::write(std::string("foo_netease [input] 解码器「") +
							(chosen->get_name_() ? chosen->get_name_() : "?") + "」打不开：" + ex.what());
						reset_stream();
					}
				}
				// 同一个扩展名可能对应多个输入组件（比如 .m4a 既有 MP4 解复用器也有 FFmpeg 封装），
				// 按扩展名把能认这个路径的都试一遍，哪个能读我们的流就用哪个。
				if (!opened && !ext.empty()) {
					service_enum_t<input_entry> e;
					service_ptr_t<input_entry> p;
					while (e.next(p)) {
						if (!p.is_valid()) continue;
						if (chosen_ok && p.get_ptr() == chosen.get_ptr()) continue;
						if (!p->is_our_path(service_path.c_str(), ext.c_str())) continue;
						try {
							p->open_for_decoding(m_decoder, stream, service_path.c_str(), p_abort);
							opened = true;
							netease_log::write(std::string("foo_netease [input] 改用解码器「") +
								(p->get_name_() ? p->get_name_() : "?") + "」成功（格式=" + ext + "）");
							break;
						} catch (const std::exception & ex) {
							last_error = ex.what();
							netease_log::write(std::string("foo_netease [input] 解码器「") +
								(p->get_name_() ? p->get_name_() : "?") + "」打不开：" + ex.what());
							reset_stream();
						}
					}
				}
				if (!opened) {
					netease_log::write("foo_netease [input] 按扩展名试的解码器都不行，回退让框架按路径选择（格式=" +
						(format_type.empty() ? std::string("未知") : format_type) + "）");
					input_entry::g_open_for_decoding(m_decoder, stream, service_path.c_str(), p_abort);
					opened = true;
				}
			} catch (const std::exception & ex) {
				// 把"打开解码器"这一步的失败原因留下来——不然用户只会看到一句
				// 通用的"无法打开用于播放的项目"。
				netease_log::write(std::string("foo_netease [input] 打开解码器失败：") + ex.what());
				throw;
			}
		}
	}

	// 断网且这首歌没缓存：用占位静音让打开成功，foobar 会静默跳到下一首（不弹错误框）。
	bool open_silent_skip(int64_t id, abort_callback & abort) {
		(void)abort;
		const std::string wav = ensure_silent_wav();
		if (wav.empty()) return false;
		try {
			abort_callback_dummy no_abort;   // 本地 WAV：不用调用方的 abort（避免被当成「用户中止」）
			service_ptr_t<file> f;
			filesystem::g_open(f, wav.c_str(), filesystem::open_mode_read, no_abort);
			input_entry::g_open_for_decoding(m_decoder, f, wav.c_str(), no_abort);
		} catch (const std::exception & ex) {
			netease_log::write(std::string("foo_netease [input] 占位静音打不开：") + ex.what());
			return false;
		}
		netease_data::note_silent_skip(id);
		netease_log::write("foo_netease [input] 断网且这首歌没有缓存，静默跳过 id=" + std::to_string(id));
		// 占位静音只负责让这次打开成功（不弹错误框）；紧接着主线程直接跳到下一首缓存的歌，
		// 不要让 foobar 一首首打开占位曲目（切换太快会把 ESLyric 等插件搞崩）。
		schedule_offline_jump(id);
		return true;
	}

	void get_info(file_info & p_info, abort_callback & p_abort) {
		const int call = g_get_info_calls.fetch_add(1);
		const bool log_this = call < 6;

		netease::TrackInfo track;
		const bool cache_hit = netease::MetaCache::instance().get(m_id, track);
		if (log_this) {
			netease_log::write("foo_netease [input] get_info #" + std::to_string(call) +
				" path=" + m_path.c_str() + " 缓存命中=" + (cache_hit ? "是" : "否") +
				" 标题=「" + track.title + "」");
		}
		if (!cache_hit && system_online()) {
			// 缓存未命中（例如用户直接拖入 netease:// 链接）：同步取一次。断网时跳过，别卡住。
			netease::CookieJar jar;
			std::unique_ptr<netease::NeteaseApi> holder;
			make_api(jar, holder, p_abort);
			std::vector<int64_t> ids{ m_id };
			std::vector<netease::TrackInfo> out;
			netease::ApiCall call = holder->song_details(ids, out);
			if (call.ok && !out.empty()) {
				track = out[0];
				netease::MetaCache::instance().put(track);
			}
		}
		if (p_abort.is_aborting()) return;   // 被取消就别再往下写元数据了

		if (log_this) {
			netease_log::write("foo_netease [input]   → 写入 title=「" + track.title +
				"」artist=「" + track.artists + "」album=「" + track.album +
				"」时长ms=" + std::to_string(track.duration_ms));
		}
		// 无音源的曲目直接在标题前加标记：不依赖播放列表的颜色规则，一眼就能看到。
		const bool no_source = netease_data::is_no_source(m_id);
		if (!track.title.empty()) {
			if (no_source) {
				const std::string marked = "〔无音源〕" + track.title;
				p_info.meta_set("title", marked.c_str());
			} else {
				p_info.meta_set("title", track.title.c_str());
			}
		}
		if (!track.artists.empty()) p_info.meta_set("artist", track.artists.c_str());
		if (!track.album.empty()) p_info.meta_set("album", track.album.c_str());
		if (track.duration_ms <= 0) {
			// 网易云对少数曲目（云盘、翻唱等）返回的 dt 是 0，列表里就没有时长。
			// 这里直接读文件头拿**精确**时长（FLAC 的总采样数 / MP4 的 mvhd），
			// 不做码率估算。结果按 id 缓存，同一首只读一次。
			static std::mutex s_estMutex;
			static std::unordered_map<int64_t, int64_t> s_estMs;
			int64_t est = 0;
			{
				std::lock_guard<std::mutex> lock(s_estMutex);
				auto it = s_estMs.find(m_id);
				if (it != s_estMs.end()) est = it->second;
			}
			if (est <= 0 && system_online()) {
				try {
					netease::CookieJar jar;
					std::unique_ptr<netease::NeteaseApi> holder;
					make_api(jar, holder, p_abort);
					const std::string lvl = m_level.empty()
						? netease::Session::instance().quality() : m_level;
					netease::SongUrlInfo u = holder->song_url_with_fallback(m_id, lvl);
					if (!u.url.empty()) {
						netease::CookieJar probe_jar;
						probe_jar.deserialize(netease::Session::instance().cookie_header());
						netease::HttpRequestOptions opt;
						opt.timeout_ms = 15000;
						opt.headers.push_back({ "Referer", "https://music.163.com" });
						opt.headers.push_back({ "User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64)" });
						opt.abort_requested = [&p_abort] { return p_abort.is_aborting(); };
						netease::HttpStream stream;
						std::string err;
						if (stream.open(u.url, probe_jar, opt, 0, &err)) {
							std::vector<char> buf(96 * 1024);
							const int64_t got = stream.read(buf.data(), buf.size(), &err);
							stream.close();
							if (got > 0) {
								est = probe_duration_ms(
									reinterpret_cast<const unsigned char *>(buf.data()),
									static_cast<size_t>(got));
							}
						}
					}
				} catch (...) {
				}
				if (est > 0) {
					std::lock_guard<std::mutex> lock(s_estMutex);
					s_estMs[m_id] = est;
					netease_log::write("foo_netease: 曲目 " + std::to_string(m_id) +
						" 接口没给时长，从文件头读出 " + std::to_string(est / 1000) + " 秒");
				}
			}
			if (est > 0) track.duration_ms = est;
		}
		if (track.duration_ms > 0) p_info.set_length(static_cast<double>(track.duration_ms) / 1000.0);
		// 音轨号：不写的话播放列表那一列就是问号，也没法按序号排序。
		if (track.track_number > 0) {
			p_info.meta_set("tracknumber", std::to_string(track.track_number).c_str());
		} else {
			p_info.meta_set("tracknumber", "");   // 明确置空，避免显示成未知
		}
		if (track.fee == 0) p_info.info_set("netease_fee", "free");

		// 自定义字段留给 metadb_display_field_provider / titleformat 用。
		p_info.meta_set("netease_id", std::to_string(m_id).c_str());
		// 供播放列表颜色规则置灰用（可选）。
		if (no_source) {
			p_info.meta_set("netease_nosource", "1");
		}
		// 源歌单内序号：加一列 %netease_no% 就能在本地乱序后按它一键还原歌单原顺序。
		if (m_playlist_no > 0) {
			p_info.meta_set("netease_no", std::to_string(m_playlist_no).c_str());
			// 顺便补上 foobar2000 自己的序号字段，方便直接用现成的列
			if (track.track_number <= 0) {
				p_info.meta_set("tracknumber", std::to_string(m_playlist_no).c_str());
			}
		}
		const std::string level = m_level.empty() ? netease::Session::instance().quality() : m_level;
		p_info.meta_set("netease_level", level.c_str());

		// 歌词两条路都铺：
		//   1) 写成 <profile>\lyrics 下的 .lrc —— 「本地歌词文件夹」类显示端（ESLyric）用；
		//   2) 照旧作为**运行时标签**提供 —— 只存在于内存、绝不写进任何文件；webview2 那类
		//      按标签读歌词的界面，对 netease:// 这种伪流只会走这条路（它们的本地文件查找
		//      要求曲目是真实文件，伪流定位不到目录）。
		// 「不需要时清理」不冲突：标签随会话消失，.lrc 归「清除全部数据」/ 七天自动清理管。
		{
			std::string lyric, enhanced;
			const bool has_plain = netease_lyric::get_cached(m_id, lyric) && !lyric.empty();
			const bool has_enh = netease_lyric::get_cached_enhanced(m_id, enhanced) && !enhanced.empty();
			if (has_plain || has_enh) {
				// 有逐字版权就给增强型：ESLyric 看到词级 <mm:ss.xxx> 标签会逐字着色。
				const std::string & body = has_enh ? enhanced : lyric;
				netease_lyric::ensure_lrc_file(m_id, track.artists, track.title, body);
				// 标签：带时间戳的归 SYNCEDLYRICS（同步），纯文本归 UNSYNCEDLYRICS；
				// LYRICS 两个都填 —— 各显示端读的字段名不一样，都伺候到。
				p_info.meta_set("LYRICS", body.c_str());
				if (body.find('[') != std::string::npos) {
					p_info.meta_set("SYNCEDLYRICS", body.c_str());
				} else {
					p_info.meta_set("UNSYNCEDLYRICS", body.c_str());
				}
				static std::atomic<int> lyric_logged{ 0 };
				if (lyric_logged.fetch_add(1) < 3) {
					netease_log::write("foo_netease [input] 歌词已备好（id=" +
						std::to_string(m_id) + "，" + std::to_string(body.size()) + " 字节" +
						(has_enh ? "（增强型）" : "") + "）：.lrc 已写、标签已给");
				}
			}
		}

		// 技术信息（采样率 / 声道 / 位深 / 码率）只能问被委托的解码器：
		// 我们自己拿不到这些，而状态栏和「属性」都看它们。
		// 只搬技术字段，不搬 title/artist —— 元数据仍以我们缓存里的为准。
		if (m_decoder.is_valid()) {
			try {
				file_info_impl tech;
				m_decoder->get_info(0, tech, p_abort);
				static const char * const kTechFields[] = {
					"samplerate", "channels", "bitspersample", "bitrate",
					"bitrate_dynamic", "encoding", "codec"
				};
				for (const char * name : kTechFields) {
					const char * value = tech.info_get(name);
					if (value && *value) p_info.info_set(name, value);
				}
				// 记下来：下次"只读元数据"的 get_info 也能带上这些字段。
				store_tech(m_id, tech);
				refresh_info_deferred(std::string(m_path.c_str()));
				if (log_this) {
					netease_log::write(std::string("foo_netease [input]   → 技术信息 ") +
						"samplerate=" + (tech.info_get("samplerate") ? tech.info_get("samplerate") : "?") +
						" channels=" + (tech.info_get("channels") ? tech.info_get("channels") : "?") +
						" bits=" + (tech.info_get("bitspersample") ? tech.info_get("bitspersample") : "?") +
						" bitrate=" + (tech.info_get("bitrate") ? tech.info_get("bitrate") : "?"));
				}
			} catch (const std::exception & ex) {
				if (log_this) {
					netease_log::write(std::string("foo_netease [input]   取技术信息失败：") + ex.what());
				}
			}
		}

		// 没有解码器时（只读元数据）用缓存补上技术字段：
		// 不补的话状态栏左下角的 kbps/Hz 就是问号。
		apply_cached_tech(m_id, p_info);
	}

	t_filestats2 get_stats2(uint32_t f, abort_callback & a) {
		// 播放时向被委托的解码器要真实统计信息（状态栏的码率/采样率就从这来）。
		// 只做元数据读取（m_decoder 还没建立）时返回"未知"。
		if (m_decoder.is_valid()) return m_decoder->get_stats2_(m_path, f, a);
		return t_filestats2{};
	}

	void decode_initialize(unsigned p_flags, abort_callback & p_abort) {
		if (!m_decoder.is_valid()) throw exception_io_data("内部错误：没有可用的解码器");
		m_decoder->initialize(0, p_flags, p_abort);
	}
	bool decode_run(audio_chunk & p_chunk, abort_callback & p_abort) {
		return m_decoder.is_valid() && m_decoder->run(p_chunk, p_abort);
	}
	void decode_seek(double p_seconds, abort_callback & p_abort) {
		if (m_decoder.is_valid()) m_decoder->seek(p_seconds, p_abort);
	}
	bool decode_can_seek() { return m_decoder.is_valid() && m_decoder->can_seek(); }

	// 下面三个 input_stubs 里有默认实现，但对"委托式输入"来说必须显式转发，
	// 否则 foobar2000 拿不到解码器报告的动态信息（码率、采样率、流内切曲等）。
	bool decode_get_dynamic_info(file_info & p_out, double & p_timestamp_delta) {
		return m_decoder.is_valid() && m_decoder->get_dynamic_info(p_out, p_timestamp_delta);
	}
	bool decode_get_dynamic_info_track(file_info & p_out, double & p_timestamp_delta) {
		return m_decoder.is_valid() && m_decoder->get_dynamic_info_track(p_out, p_timestamp_delta);
	}
	void decode_on_idle(abort_callback & p_abort) {
		if (m_decoder.is_valid()) m_decoder->on_idle(p_abort);
	}

	void retag(const file_info &, abort_callback &) { throw exception_tagging_unsupported(); }
	void remove_tags(abort_callback &) { throw exception_tagging_unsupported(); }

	static bool g_is_our_content_type(const char *) { return false; }
	static bool g_is_our_path(const char * p_path, const char *) {
		return p_path && std::strncmp(p_path, "netease://", 10) == 0;
	}
	static const char * g_get_name() { return "Netease Cloud Music"; }
	static GUID g_get_guid() {
		// 本输入组件的 GUID。替换代码复用时必须换成自己的。
		static const GUID guid = { 0xccf6a246, 0x1f26, 0x4b7a, { 0x81, 0xc5, 0xcd, 0x8d, 0xe9, 0xdb, 0xe7, 0xe6 } };
		return guid;
	}
	static GUID g_get_preferences_guid() { return pfc::guid_null; }

private:
	int64_t m_id = 0;
	int64_t m_playlist_no = 0;
	std::string m_level;
	pfc::string8 m_path;
	service_ptr_t<input_decoder> m_decoder;
};

static input_singletrack_factory_t<netease_input> g_netease_input_factory;

// 让它出现在「打开文件」对话框的类型列表里（纯枚举用途，实际入口是浏览窗口）。
DECLARE_FILE_TYPE("Netease Cloud Music tracks", "*.netease");

// 用我们自己的 HTTP 客户端（带 Cookie 与 Referer）拉一小段，看服务端到底给的是什么。
// 目的：把"云盘资源需要鉴权"和"上传的文件格式解不了"这两种完全不同的故障分开。
// 内置 HTTP 输入不会带我们的 Cookie/Referer，所以它拿到的结果可能和这里完全不同。

} // namespace

