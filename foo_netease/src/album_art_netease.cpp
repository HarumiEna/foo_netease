#include "stdafx.h"

#include <cstdlib>
#include <cstring>
#include <atomic>
#include <wininet.h>
#include <filesystem>
#include <fstream>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "helpers/album_art_helpers.h"

#include "component_log.h"
#include "core/api.h"
#include "core/http.h"
#include "core/meta_cache.h"
#include "cover_cache.h"
#include "netease_data.h"
#include "song_cache.h"
#include "win_utf8.h"
#include "session.h"

// 封面（album art）。
//
// 为什么做成 album_art_fallback 而不是普通的 album_art_extractor：
// 网易云的封面不在文件里，而是一个 CDN 图片地址（元数据里的 al.picUrl）。
// foobar2000 的 fallback 接口正是在"内置/外挂/其它来源都拿不到图"时被调用的，
// 拿到 metadb 句柄后我们可以自己决定怎么去取图 —— 正好用来做在线查封面。
//
// 另外有一层内存缓存 + 播放开始时预取（见 cover_cache.h 的注释）：
// 切歌会取消未完成的封面请求，不预取的话封面就会停在旧图上。

namespace {

#pragma comment(lib, "wininet.lib")

bool is_cover_type(const GUID & what) {
	return what == album_art_ids::cover_front || what == album_art_ids::cover_back;
}

// 从 netease://song/<id>... 里取歌曲 id；不是我们的路径返回 0。
int64_t parse_song_id(const char * path) {
	const char prefix[] = "netease://song/";
	if (!path) return 0;
	if (std::strncmp(path, prefix, sizeof(prefix) - 1) != 0) return 0;
	const int64_t id = std::strtoll(path + sizeof(prefix) - 1, nullptr, 10);
	return id > 0 ? id : 0;
}

// ---- 离线时快速失败 ----
// 封面加载线程是串行的：一张没缓存的封面去等网络超时，会把后面已经缓存的封面全堵住。
// 断网（系统报告没网络）或者刚才的封面下载因为网络失败过时，直接跳过在线请求，
// 让已缓存的封面立刻显示；网络恢复后（最多 30 秒退避）自动继续在线获取。
std::atomic<uint64_t> g_cover_offline_since_ms{ 0 };   // 0 = 没在退避

uint64_t now_tick_ms() { return static_cast<uint64_t>(::GetTickCount64()); }

bool cover_online_allowed() {
	if (std::getenv("FOO_NETEASE_COVER_OFFLINE") || std::getenv("FOO_NETEASE_FORCE_OFFLINE")) return false;   // 测试/调试：强制按断网处理
	DWORD flags = 0;
	if (!::InternetGetConnectedState(&flags, 0)) return false;
	const uint64_t since = g_cover_offline_since_ms.load();
	if (since != 0 && now_tick_ms() - since < 30000) return false;
	return true;
}

void note_cover_offline() { g_cover_offline_since_ms.store(now_tick_ms()); }
void note_cover_online_ok() { g_cover_offline_since_ms.store(0); }

// 取封面图字节。走我们自己的 HTTP 层（带登录 Cookie / Referer），
// abort 贯穿，用户取消时不会白等满超时。
bool fetch_cover_bytes(const std::string & url, std::string & bytes, abort_callback & abort) {
	if (!cover_online_allowed()) return false;
	netease::CookieJar jar;
	jar.deserialize(netease::Session::instance().cookie_header());
	netease::HttpRequestOptions options;
	options.timeout_ms = 6000;
	options.headers.push_back({ "Referer", "https://music.163.com" });
	options.headers.push_back({ "User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64)" });
	options.abort_requested = [&abort] { return abort.is_aborting(); };

	netease::HttpResult result = netease::http_get(url, jar, options);
	if (!result.ok) {
		if (result.error.find("已取消") == std::string::npos &&
			result.error.find("WinHttp") != std::string::npos) {
			note_cover_offline();
		}
		netease_log::write("foo_netease: 封面下载失败 —— " + result.error);
		return false;
	}
	note_cover_online_ok();
	bytes = std::move(result.response.body);
	return !bytes.empty();
}

// 按设置里的「封面尺寸」给 picUrl 拼上 param=<边长>y<边长>（issue #5）。
// 尺寸设成「原图」时原样返回。**下载歌曲嵌封面显式用的是原图，不经过这里。**
std::string sized_cover_url(const std::string & url) {
	const int px = netease::Session::instance().cover_size();
	if (px <= 0 || url.empty()) return url;   // 0 = 原图
	const std::string param = "param=" + std::to_string(px) + "y" + std::to_string(px);
	const size_t p = url.find("param=");
	if (p != std::string::npos) {
		const size_t amp = url.find('&', p);
		return url.substr(0, p) + param + (amp == std::string::npos ? std::string() : url.substr(amp));
	}
	return url + (url.find('?') == std::string::npos ? "?" : "&") + param;
}

// 查封面地址：先看元数据缓存，未命中再补一次接口（和 input 的 get_info 同一条路径）。
std::string cover_url_for(int64_t id, abort_callback & abort) {
	netease::TrackInfo track;
	if (netease::MetaCache::instance().get(id, track) && !track.cover_url.empty()) return sized_cover_url(track.cover_url);

	if (!cover_online_allowed()) return std::string();
	netease::CookieJar jar;
	jar.deserialize(netease::Session::instance().cookie_header());
	auto api = std::make_unique<netease::NeteaseApi>(jar, 8000);
	api->set_abort([&abort] { return abort.is_aborting(); });
	std::vector<int64_t> ids{ id };
	std::vector<netease::TrackInfo> out;
	netease::ApiCall call = api->song_details(ids, out);
	if (call.ok && !out.empty()) {
		netease::MetaCache::instance().put(out[0]);
		return sized_cover_url(out[0].cover_url);
	}
	return std::string();
}

// 一次封面查询的实例：真正下载发生在 query() 里，foobar2000 需要图时才会调用。
class netease_cover_instance : public album_art_extractor_instance_v2 {
public:
	// 这张图该跟着谁走：
	//   pinned      —— 钉死在 open() 那一条上（列表逐行封面就是这种）；
	//   now_playing —— 每次 query() 重新取正在播放那首（「封面跟随：正在播放」替过来时用）；
	//   focused     —— 每次 query() 重新取当前选中那首（「封面跟随：选中项」替过来时用）。
	// 后两种必须每次重取：foobar2000 会按条目缓存提取器实例，钉死的话换歌/换选中项后一直吐旧图。
	enum class target { pinned, now_playing, focused };
	netease_cover_instance(int64_t id, std::string url, target t)
		: m_id(id), m_url(std::move(url)), m_target(t) {}

	// 按 id 出图：先缓存、再下载，被取消就等一下预取。
	album_art_data_ptr query_for(int64_t id, abort_callback & p_abort) {
		if (id <= 0) throw exception_album_art_not_found();
		{
			std::string cached;
			if (netease_cover::get(id, cached)) {
				return album_art_data_impl::g_create(cached.data(), cached.size());
			}
		}
		if (!cover_online_allowed()) throw exception_album_art_not_found();
		if (id != m_id) {
			m_id = id;
			m_url = cover_url_for(id, p_abort);
			m_bytes.clear();
			m_cached = false;
		}
		if (m_url.empty()) m_url = cover_url_for(id, p_abort);
		if (m_url.empty()) throw exception_album_art_not_found();
		p_abort.check();
		if (!m_cached) {
			std::string bytes;
			if (fetch_cover_bytes(m_url, bytes, p_abort)) {
				netease_cover::put(m_id, bytes);
				m_bytes = std::move(bytes);
				m_cached = true;
			} else if (netease_cover::wait_for(m_id, bytes, 4000)) {
				m_bytes = std::move(bytes);
				m_cached = true;
			} else {
				throw exception_album_art_not_found();
			}
		}
		return album_art_data_impl::g_create(m_bytes.data(), m_bytes.size());
	}

	// 当前该显示哪首歌的封面。
	int64_t target_id() const {
		if (m_target == target::now_playing) {
			const int64_t now = parse_song_id(netease_data::now_playing_path().c_str());
			return now > 0 ? now : m_id;
		}
		if (m_target == target::focused) {
			const int64_t focus = parse_song_id(netease_data::focus_path().c_str());
			return focus > 0 ? focus : m_id;
		}
		return m_id;
	}

	album_art_data_ptr query(const GUID & what, abort_callback & p_abort) override {
		if (!is_cover_type(what)) throw exception_album_art_not_found();
		return query_for(target_id(), p_abort);
	}

	album_art_path_list::ptr query_paths(const GUID & what, abort_callback & p_abort) override {
		if (!is_cover_type(what)) throw exception_album_art_not_found();
		const int64_t id = target_id();
		if (id <= 0) throw exception_album_art_not_found();
		std::string url = m_url;
		if (id != m_id || url.empty()) url = cover_url_for(id, p_abort);
		if (url.empty()) throw exception_album_art_not_found();
		return fb2k::service_new<album_art_path_list_impl>(url.c_str());
	}

private:
	int64_t m_id = 0;
	std::string m_url;
	std::string m_bytes;      // 下载到的图片字节
	bool m_cached = false;
	target m_target = target::pinned;
};

class netease_album_art_fallback : public album_art_fallback {
public:
	album_art_extractor_instance_v2::ptr open(metadb_handle_list_cref items,
		pfc::list_base_const_t<GUID> const & ids, abort_callback & p_abort) override {
		// 兜底：这个函数跑在封面加载线程，抛任何非 foobar2000 的异常都可能直接把进程带走，
		// 所以统一收敛成"没有封面"。
		try {
		// 取哪首歌的封面：默认按请求方给的那条出图（播放列表逐行画封面就是这条路）。
		//
		// 设置里的「封面跟随」只管一件事：歌词窗口上面那块大封面该跟着谁 ——
		//   正在播放：面板问的是“选中项”时，改成正在播放那首；
		//   选中项  ：面板问的是“正在播放”时，改成选中那首。
		// 两个 id 都对得上（面板本来就跟着它要的那首）时不动，列表其余各行也不动。
		//
		// 请求里没有网易云曲目（本地文件等）就是没有封面，不拿别的歌顶替。
		// 注意：这里**不能**调用 playback_control::get_now_playing()。
		// open() 跑在“专辑封面加载线程”上，那样会让进程崩掉
		//（实测崩溃：专辑封面加载线程=>album_art_manager_v2::open，函数栈检查失败）。
		// 正在播放 / 选中项的路径都由主线程的回调写好，这里只读缓存。
		int64_t asked_id = 0;
		for (t_size i = 0; i < items.get_count(); ++i) {
			asked_id = parse_song_id(items[i]->get_path());
			if (asked_id > 0) break;
		}
		if (asked_id <= 0) throw exception_album_art_not_found();

		// 「封面跟随」模式：0=面板自己决定（默认，组件完全不干预 —— 列表里每行都是
		// 自己那首的封面，没有就是没有）；1=正在播放；2=选中项。1/2 只在面板问的那首
		// 和设置里要跟的那首对不上时代换，代价是列表里那一行的封面也会跟着变。
		const int follow_mode = netease::Session::instance().cover_follow_mode();
		const int64_t now_id = parse_song_id(netease_data::now_playing_path().c_str());
		const int64_t focus_id = parse_song_id(netease_data::focus_path().c_str());
		int64_t id = asked_id;
		netease_cover_instance::target target = netease_cover_instance::target::pinned;
		if (follow_mode == 1) {
			// 跟随正在播放：面板问的是选中那首 → 换成正在播放那首。
			if (now_id > 0 && focus_id > 0 && asked_id == focus_id && focus_id != now_id) {
				id = now_id;
				target = netease_cover_instance::target::now_playing;
			}
		} else if (follow_mode == 2) {
			// 跟随选中项：面板问的是正在播放那首 → 换成选中那首。
			if (now_id > 0 && focus_id > 0 && asked_id == now_id && now_id != focus_id) {
				id = focus_id;
				target = netease_cover_instance::target::focused;
			}
		}

		bool want_cover = false;
		for (t_size i = 0; i < ids.get_count(); ++i) {
			if (is_cover_type(ids[i])) { want_cover = true; break; }
		}
		if (!want_cover) throw exception_album_art_not_found();

		// 优先本地缓存：封面已经缓存过（磁盘/内存）就不再查封面地址、不联网。
		const bool cover_cached = netease_cover::has(id);
		std::string url;
		if (!cover_cached) {
			if (!cover_online_allowed()) throw exception_album_art_not_found();
			url = cover_url_for(id, p_abort);
			if (url.empty()) throw exception_album_art_not_found();
		}

		// 取证用：把“请求方给的条目”也打出来 —— 自动切歌 / 切换选中项时
		// 到底有没有人来要图，一眼就能看出来。
		{
			std::string asked = "无";
			if (items.get_count() > 0) {
				const char * first = items[0]->get_path();
				asked = std::string("共 ") + std::to_string(items.get_count()) + " 条，首条=" +
					(first ? first : "(null)");
			}
			const char * mode_name = (follow_mode == 1) ? "正在播放" : ((follow_mode == 2) ? "选中项" : "面板自己决定");
			netease_log::write("foo_netease: 封面请求 —— 请求方给的是[" + asked + "]，封面跟随=" +
				mode_name + "，要 id=" + std::to_string(asked_id) +
				"，最终用 id=" + std::to_string(id) +
				(cover_cached ? std::string("（本地缓存命中，不请求在线）")
					: (" -> " + url)) +
				(id != asked_id ? "（面板要的不是设置里跟随的那首，按设置换掉）" : ""));
		}
		return fb2k::service_new<netease_cover_instance>(id, url, target);
		} catch (const exception_album_art_not_found &) {
			throw;   // foobar2000 自己的"没有封面"，照常传递
		} catch (const std::exception & ex) {
			netease_log::write(std::string("foo_netease: 封面回退异常 —— ") + ex.what());
			throw exception_album_art_not_found();
		} catch (...) {
			netease_log::write("foo_netease: 封面回退遇到未知异常");
			throw exception_album_art_not_found();
		}
	}
};

FB2K_SERVICE_FACTORY(netease_album_art_fallback);

} // namespace

// 封面字节缓存 + 预取（声明见 cover_cache.h）

namespace netease_cover {

namespace {

const size_t kMaxBytes = 32u * 1024u * 1024u;   // 最多缓存 32 MB 封面

std::mutex g_mutex;
std::unordered_map<int64_t, std::shared_ptr<const std::string>> g_bytes;
std::list<int64_t> g_order;          // 先进先出，用来淘汰
size_t g_total = 0;
std::set<int64_t> g_inflight;        // 正在后台下载的

void evict_locked() {
	while (g_total > kMaxBytes && !g_order.empty()) {
		const int64_t victim = g_order.front();
		g_order.pop_front();
		auto it = g_bytes.find(victim);
		if (it == g_bytes.end()) continue;
		g_total -= it->second->size();
		g_bytes.erase(it);
	}
}

void store_memory(int64_t id, const std::string & bytes) {
	std::lock_guard<std::mutex> lock(g_mutex);
	auto old = g_bytes.find(id);
	if (old != g_bytes.end()) {
		g_total -= old->second->size();
		g_order.remove(id);
	}
	auto copy = std::make_shared<const std::string>(bytes);
	g_total += copy->size();
	g_bytes[id] = copy;
	g_order.push_back(id);
	evict_locked();
}

bool read_file_bytes(const std::string & path, std::string & out) {
	std::error_code ec;
	const std::filesystem::path p(netease::to_wide(path));
	const auto sz = std::filesystem::file_size(p, ec);
	if (ec || sz == 0 || sz > 32u * 1024u * 1024u) return false;
	std::ifstream in(p, std::ios::binary);
	if (!in) return false;
	out.resize(static_cast<size_t>(sz));
	in.read(&out[0], static_cast<std::streamsize>(sz));
	if (!in) { out.clear(); return false; }
	return true;
}

void write_file_bytes(const std::string & path, const std::string & bytes) {
	std::error_code ec;
	const std::filesystem::path p(netease::to_wide(path));
	std::filesystem::create_directories(p.parent_path(), ec);
	std::ofstream out(p, std::ios::binary | std::ios::trunc);
	if (!out) return;
	out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

} // namespace

bool get(int64_t id, std::string & bytes) {
	if (id <= 0) return false;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		auto it = g_bytes.find(id);
		if (it != g_bytes.end()) {
			bytes = *it->second;
			return true;
		}
	}
	// 内存没有 → 看磁盘缓存（按当前尺寸存；重启后不用重新下载）。
	// 缓存上限设成 0 = 关闭缓存：不读盘，也不再写盘。
	if (netease::Session::instance().cover_cache_limit_mb() <= 0) return false;
	const int px = netease::Session::instance().cover_size();
	const std::string p = netease_cache::cover_path(id, px);
	if (read_file_bytes(p, bytes)) {
		store_memory(id, bytes);
		netease_cache::touch(p);
		return true;
	}
	// 当前尺寸没有 → 看「原图」缓存（下载歌曲时存进来的封面），有就用它，不再联网。
	if (px != 0) {
		const std::string orig = netease_cache::cover_path(id, 0);
		if (read_file_bytes(orig, bytes)) {
			store_memory(id, bytes);
			netease_cache::touch(orig);
			return true;
		}
	}
	return false;
}

bool has(int64_t id) {
	if (id <= 0) return false;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_bytes.count(id)) return true;
	}
	if (netease::Session::instance().cover_cache_limit_mb() <= 0) return false;
	const int px = netease::Session::instance().cover_size();
	std::error_code ec;
	const std::filesystem::path p(netease::to_wide(netease_cache::cover_path(id, px)));
	if (std::filesystem::exists(p, ec) && !ec) return true;
	if (px != 0) {
		std::error_code ec2;
		const std::filesystem::path orig(netease::to_wide(netease_cache::cover_path(id, 0)));
		if (std::filesystem::exists(orig, ec2) && !ec2) return true;
	}
	return false;
}

void put(int64_t id, const std::string & bytes) {
	if (id <= 0 || bytes.empty()) return;
	store_memory(id, bytes);
	if (netease::Session::instance().cover_cache_limit_mb() <= 0) return;   // 关闭缓存：不写盘
	const std::string p = netease_cache::cover_path(id, netease::Session::instance().cover_size());
	write_file_bytes(p, bytes);
	netease_cache::maintain_async();
}

void put_original(int64_t id, const std::string & bytes) {
	if (id <= 0 || bytes.empty()) return;
	store_memory(id, bytes);
	if (netease::Session::instance().cover_cache_limit_mb() <= 0) return;
	const std::string p = netease_cache::cover_path(id, 0);
	write_file_bytes(p, bytes);
	netease_cache::maintain_async();
}

void clear() {
	std::lock_guard<std::mutex> lock(g_mutex);
	g_bytes.clear();
	g_order.clear();
	g_total = 0;
}

size_t count() {
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_bytes.size();
}

void nudge_ui_repaint() {
	fb2k::splitTask([] {
		fb2k::inMainThread([] {
			if (HWND main = core_api::get_main_window()) {
				// UPDATENOW：立刻重画，而不是等下一次 WM_PAINT ——
				// 目的就是逼封面元素重新取一次图。
				::RedrawWindow(main, nullptr, nullptr,
					RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
			}
		});
	});
}

bool wait_for(int64_t id, std::string & bytes, int timeout_ms) {
	if (id <= 0) return false;
	const int64_t deadline = static_cast<int64_t>(::GetTickCount64()) + timeout_ms;
	for (;;) {
		if (get(id, bytes)) return true;
		bool busy = false;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			busy = g_inflight.count(id) > 0;
		}
		if (!busy) return false;   // 没人正在下载，别白等
		if (static_cast<int64_t>(::GetTickCount64()) >= deadline) return false;
		::Sleep(30);
	}
}

void prefetch_async(int64_t id) {
	if (id <= 0) return;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_bytes.count(id)) return;
	}
	// 磁盘上已有当前尺寸的封面：直接算命中，不用再去解析地址/下载。
	if (netease_cover::has(id)) return;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_inflight.insert(id).second) return;
	}
	fb2k::splitTask([id] {
		std::string bytes;
		abort_callback_dummy no_abort;
		if (!netease_cover::get(id, bytes) && cover_online_allowed()) {
			const std::string url = cover_url_for(id, no_abort);
			if (!url.empty() && fetch_cover_bytes(url, bytes, no_abort)) {
				netease_cover::put(id, bytes);
				netease_log::write("foo_netease: 封面已预取 id=" + std::to_string(id) +
					"（" + std::to_string(bytes.size()) + " 字节，缓存 " +
					std::to_string(netease_cover::count()) + " 张）");
				// 封面真的备好了，这时候推重绘才有意义：
				// 太早推的话元素重画出来的还是上一张。
				nudge_ui_repaint();
			}
		}
		std::lock_guard<std::mutex> lock(g_mutex);
		g_inflight.erase(id);
	});
}

} // namespace netease_cover

