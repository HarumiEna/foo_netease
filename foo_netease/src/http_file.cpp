#include "stdafx.h"
#include "http_file.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "component_log.h"
#include "song_cache.h"
#include "win_utf8.h"

namespace netease {

namespace {

// 小幅前跳（例如解码器回头重读几个 KB 的帧头）不值得重开连接：
// 在同一连接上把中间字节读掉丢弃即可。跳得更远就重开 + Range，省带宽。
const uint64_t kForwardSkip = 512 * 1024;

// 后台把整首歌下载到 cache_final（先后缀 .part，完成后改名）。
// 用在解码器不按顺序读的曲目（例如 MP3 先跳到文件尾读 ID3）：这时没法靠
// "顺带写缓存"，就单独下一个完整文件。同一个目标不会同时跑两个。
void download_cache_async(std::string url, CookieJar jar, std::string final_path) {
	static std::mutex g_bg_mutex;
	static std::set<std::string> g_bg_active;
	{
		std::lock_guard<std::mutex> lock(g_bg_mutex);
		if (!g_bg_active.insert(final_path).second) return;
	}
	fb2k::splitTask([url = std::move(url), jar = std::move(jar), final_path = std::move(final_path)]() mutable {
		const bool ok = [&]() -> bool {
			const std::string part = final_path + ".part";
			std::error_code ec;
			std::filesystem::create_directories(
				std::filesystem::path(netease::to_wide(netease_cache::songs_dir())), ec);
			HttpRequestOptions options;
			options.timeout_ms = 30000;
			options.headers.push_back({ "Referer", "https://music.163.com" });
			options.headers.push_back({ "User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64)" });
			options.abort_requested = [] { return false; };
			HttpStream stream;
			std::string error;
			if (!stream.open(url, jar, options, 0, &error)) return false;
			const int64_t total = stream.total_size();
			FILE * fp = nullptr;
			if (_wfopen_s(&fp, netease::to_wide(part).c_str(), L"wb") != 0 || !fp) {
				stream.close();
				return false;
			}
			uint64_t written = 0;
			std::vector<char> buf(256 * 1024);
			for (;;) {
				const int64_t n = stream.read(buf.data(), buf.size(), &error);
				if (n < 0) break;
				if (n == 0) { error.clear(); break; }
				if (std::fwrite(buf.data(), 1, static_cast<size_t>(n), fp) != static_cast<size_t>(n)) {
					error = "write";
					break;
				}
				written += static_cast<uint64_t>(n);
			}
			std::fclose(fp);
			stream.close();
			if (!error.empty() || written == 0 || (total > 0 && static_cast<int64_t>(written) != total)) {
				_wremove(netease::to_wide(part).c_str());
				return false;
			}
			// 顺带缓存那边如果已经写好了，保留它即可。
			if (std::filesystem::exists(std::filesystem::path(netease::to_wide(final_path)), ec) && !ec) {
				_wremove(netease::to_wide(part).c_str());
				return true;
			}
			if (!::MoveFileExW(netease::to_wide(part).c_str(), netease::to_wide(final_path).c_str(),
					MOVEFILE_REPLACE_EXISTING)) {
				_wremove(netease::to_wide(part).c_str());
				return false;
			}
			return true;
		}();
		if (ok) {
			netease_log::write("foo_netease [cache] 后台下载完成 → " + final_path);
			netease_cache::index_note_file(final_path);
			netease_cache::maintain_async();
		}
		std::lock_guard<std::mutex> lock(g_bg_mutex);
		g_bg_active.erase(final_path);
	});
}

// 用我们自己的 HTTP 客户端承载远端音频流，实现 SDK 的 file 接口。
// 为什么要自己来：见 http_file.h 顶部说明 —— 内置 HTTP 输入拿不到云盘/Hi-Res 的数据，
// 而我们自己发请求 100% 拿得到。
class http_file : public file_readonly {
public:
	http_file(std::string url, CookieJar jar, std::string cache_final = std::string())
		: m_url(std::move(url)), m_jar(std::move(jar)), m_cache_final(std::move(cache_final)) {}

	~http_file() {
		// 没写完的缓存（中途停止 / 跳转放弃）直接丢掉 .part，不留垃圾。
		if (m_cache_fp) { std::fclose(m_cache_fp); m_cache_fp = nullptr; }
		if (!m_cache_part.empty()) {
			_wremove(netease::to_wide(m_cache_part).c_str());
			m_cache_part.clear();
		}
	}

	t_size read(void * p_buffer, t_size p_bytes, abort_callback & p_abort) override {
		std::lock_guard<std::mutex> lock(m_mutex);
		if (p_bytes == 0) return 0;
		if (m_size >= 0 && static_cast<int64_t>(m_pos) >= m_size) return 0;   // 已到文件末尾

		// 每个文件对象只打前几次：既能证明"解码器真的在读我们的流"，
		// 又不会因为一首歌几万次读而刷屏。
		if (m_read_log < 3) {
			++m_read_log;
			netease_log::write("foo_netease: [自建流] 解码器读取 pos=" + std::to_string(m_pos) +
				" 请求字节=" + std::to_string(p_bytes));
		}

		// 网络抖动 / 断网：这里必须「卡住等」，既不能抛异常也不能当 EOF。
		//  · 抛异常 → foobar2000 当成文件损坏，直接切下一首；
		//  · 返回 0  → 当成「播完」，同样切下一首。
		// 所以反复重连（每次都从 m_pos 用 Range 续上），网络恢复后自动接着播；
		// 等太久（约 80 秒）实在不行，才真的报错。
		std::string error;
		int64_t got = -1;
		bool retried = false;
		for (int attempt = 0; attempt < 40; ++attempt) {
			p_abort.check();   // 用户按停止 / 切歌时立刻退出重试
			if (ensure_stream(p_abort)) {
				got = m_stream->read(p_buffer, p_bytes, &error);
				if (got > 0) break;
				// 读到真结尾（或总长未知）才收工
				if (got == 0 && (m_size < 0 || static_cast<int64_t>(m_pos) >= m_size)) break;
			}
			// 出错或提前 EOF：丢掉这条连接，下一轮重连再试
			m_last_error = error;
			if (m_stream) m_stream->close();
			retried = true;
			note_error("读取重试");
			p_abort.sleep(2.0);
		}
		if (retried && got > 0) {
			static std::atomic<int> resumed{ 0 };
			if (resumed.fetch_add(1) < 20) {
				netease_log::write("foo_netease: [自建流] 断流后已重连续读 pos=" +
					std::to_string(m_pos) + " 总长=" + std::to_string(m_size));
			}
		}
		if (got <= 0 && !(got == 0 && (m_size < 0 || static_cast<int64_t>(m_pos) >= m_size))) {
			p_abort.check();
			note_error("读取");
			throw exception_io_data(("网易云音频流读取失败（@" + std::to_string(m_pos) + "）：" +
				(m_last_error.empty() ? error : m_last_error)).c_str());
		}
		if (got > 0) tee_cache(p_buffer, static_cast<size_t>(got));
		m_pos += static_cast<uint64_t>(got);
		return static_cast<t_size>(got);
	}

	t_filesize get_size(abort_callback & p_abort) override {
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_size >= 0) return static_cast<t_filesize>(m_size);
		if (!ensure_stream(p_abort)) return filesize_invalid;
		return m_size >= 0 ? static_cast<t_filesize>(m_size) : filesize_invalid;
	}

	t_filesize get_position(abort_callback &) override { return static_cast<t_filesize>(m_pos); }

	void seek(t_filesize p_position, abort_callback & p_abort) override {
		std::lock_guard<std::mutex> lock(m_mutex);
		(void)p_abort;
		if (m_size >= 0 && static_cast<int64_t>(p_position) > m_size) {
			throw exception_io_seek_out_of_range();
		}
		m_pos = static_cast<uint64_t>(p_position);
		// 不立刻断开：ensure_stream() 会判断是保持连接丢字节，还是重开 + Range。
	}

	bool can_seek() override { return true; }

	// 内容提示一律返回"未知"，让解码器自己嗅探首字节。
	// （早期这里写死过 audio/mpeg，结果 FLAC 流被标成 mp3、格式判断被直接带偏。）
	bool get_content_type(pfc::string_base &) override { return false; }

	void reopen(abort_callback &) override {
		std::lock_guard<std::mutex> lock(m_mutex);
		m_pos = 0;
		if (m_stream) m_stream->close();
	}

	bool is_remote() override { return true; }

private:
	// 把顺序读到的字节顺带写进缓存 .part。只在「从头、连续」时能成；
	// 一旦向前跳转（或从非 0 开始读）就放弃这次缓存。读到末尾且长度对上时改名。
	void tee_cache(const void * data, size_t bytes) {
		if (m_cache_final.empty()) return;
		if (!m_cache_fp) {
			if (m_pos != 0) {
				// 没从头读（解码器先跳转了）：改走后台整首下载。
				const std::string target = m_cache_final;
				abort_cache();
				if (!target.empty()) download_cache_async(m_url, m_jar, target);
				return;
			}
			std::error_code ec;
			std::filesystem::create_directories(
				std::filesystem::path(netease::to_wide(netease_cache::songs_dir())), ec);
			m_cache_part = m_cache_final + ".part";
			FILE * fp = nullptr;
			if (_wfopen_s(&fp, netease::to_wide(m_cache_part).c_str(), L"wb") != 0 || !fp) {
				m_cache_part.clear();
				m_cache_final.clear();
				return;
			}
			m_cache_fp = fp;
			m_cache_written = 0;
		}
		if (m_pos > m_cache_written) {
			// 解码器往前跳了（比如 MP3 先去读文件尾的标签）：顺序缓存写不全，
			// 改成后台整首下载到同一个缓存路径。
			const std::string target = m_cache_final;
			abort_cache();
			if (!target.empty()) download_cache_async(m_url, m_jar, target);
			return;
		}
		const uint64_t skip = m_cache_written - m_pos;
		if (bytes > skip) {
			const size_t n = bytes - static_cast<size_t>(skip);
			if (std::fwrite(static_cast<const char *>(data) + skip, 1, n, m_cache_fp) != n) {
				abort_cache();
				return;
			}
			m_cache_written += n;
		}
		if (m_size > 0 && m_cache_written >= static_cast<uint64_t>(m_size)) finish_cache();
	}

	void finish_cache() {
		if (m_cache_fp) { std::fclose(m_cache_fp); m_cache_fp = nullptr; }
		if (!m_cache_part.empty() && !m_cache_final.empty()) {
			if (::MoveFileExW(netease::to_wide(m_cache_part).c_str(),
					netease::to_wide(m_cache_final).c_str(), MOVEFILE_REPLACE_EXISTING)) {
				netease_log::write("foo_netease [cache] 歌曲已缓存 → " + m_cache_final);
				netease_cache::index_note_file(m_cache_final);
				netease_cache::maintain_async();
			} else {
				_wremove(netease::to_wide(m_cache_part).c_str());
			}
			m_cache_part.clear();
			m_cache_final.clear();
		}
	}

	void abort_cache() {
		if (m_cache_fp) { std::fclose(m_cache_fp); m_cache_fp = nullptr; }
		if (!m_cache_part.empty()) {
			_wremove(netease::to_wide(m_cache_part).c_str());
			m_cache_part.clear();
		}
		m_cache_final.clear();
	}

	void note_error(const char * what) {
		if (m_error_log < 2) {
			++m_error_log;
			netease_log::write(std::string("foo_netease: [自建流] ") + what + "失败 @" +
				std::to_string(m_pos) + " —— " + m_last_error);
		}
	}

	// 保证有一条连接，且它的交付位置不超过 m_pos。
	//  · 位置相同   -> 直接复用；
	//  · 落后一点   -> 同连接丢弃中间字节；
	//  · 落后很多或位置超前（回退）-> 关闭并用 Range 从 m_pos 重开。
	bool ensure_stream(abort_callback & p_abort) {
		if (!m_stream) m_stream = std::make_unique<HttpStream>();
		if (m_stream->is_open()) {
			const uint64_t stream_pos = m_stream->position();
			if (stream_pos == m_pos) return true;
			if (stream_pos < m_pos && m_pos - stream_pos <= kForwardSkip &&
					discard_forward(p_abort, m_pos - stream_pos)) {
				return true;
			}
			m_stream->close();
		}

		HttpRequestOptions options;
		options.timeout_ms = 30000;
		options.headers.push_back({ "Referer", "https://music.163.com" });
		options.headers.push_back({ "User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64)" });
		options.abort_requested = [&p_abort] { return p_abort.is_aborting(); };

		if (!m_stream->open(m_url, m_jar, options, m_pos, &m_last_error)) return false;

		const int64_t total = m_stream->total_size();
		if (total > 0) m_size = total;

		// 首次打开记一次。之后"从非 0 位置重开"就是解码器在跳转 —— 换音质后回跳、
		// 拖进度、解码器回头读帧头都算。判断"换音质后接着播"有没有真的落点就看这条
		// （每个文件对象最多记 4 条，免得解码器来回蹭位置把日志刷满）。
		if (!m_open_logged || (m_pos > 0 && m_reopen_log < 4)) {
			const bool first = !m_open_logged;
			m_open_logged = true;
			if (!first) ++m_reopen_log;
			netease_log::write("foo_netease: [自建流] " + std::string(first ? "打开" : "跳转重开") +
				" HTTP " + std::to_string(m_stream->status()) +
				(m_stream->range_ignored() ? "（服务端忽略 Range，顺序读取）" : "") +
				" 起点=" + std::to_string(m_pos) +
				" 总长=" + (m_size >= 0 ? std::to_string(m_size) : std::string("未知")));
		}
		return true;
	}

	bool discard_forward(abort_callback & p_abort, uint64_t bytes) {
		uint8_t scratch[16384];
		std::string error;
		while (bytes > 0) {
			if (p_abort.is_aborting()) { m_last_error = "已取消"; return false; }
			const size_t want = static_cast<size_t>((std::min)(bytes, static_cast<uint64_t>(sizeof(scratch))));
			const int64_t got = m_stream->read(scratch, want, &error);
			if (got <= 0) { m_last_error = error; return false; }
			bytes -= static_cast<uint64_t>(got);
		}
		return true;
	}

	std::string m_url;
	CookieJar m_jar;
	mutable std::mutex m_mutex;
	std::unique_ptr<HttpStream> m_stream;
	uint64_t m_pos = 0;         // 逻辑读位置（file 的游标）
	int64_t m_size = -1;        // 总长度，未知为 -1
	std::string m_last_error;
	int m_reopen_log = 0;       // 已打过几次"跳转重开"
	int m_read_log = 0;         // 已打过几次"解码器读取"
	int m_error_log = 0;        // 已打过几次错误
	bool m_open_logged = false; // 本文件对象是否已记录过连接信息

	// 顺带写缓存（可选）
	std::string m_cache_final;    // 目标路径；空 = 不缓存
	std::string m_cache_part;     // 正在写的 .part
	FILE * m_cache_fp = nullptr;
	uint64_t m_cache_written = 0;
};

} // namespace

service_ptr_t<file> open_http_stream(const std::string & url, const CookieJar & jar) {
	return fb2k::service_new<http_file>(url, jar);
}

service_ptr_t<file> open_http_stream(const std::string & url, const CookieJar & jar,
	const std::string & cache_final_path) {
	return fb2k::service_new<http_file>(url, jar, cache_final_path);
}

} // namespace netease

