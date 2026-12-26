#include "stdafx.h"

#include "scrobble.h"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "component_log.h"
#include "core/crypto.h"
#include "core/http.h"
#include "core/json.h"
#include "core/text.h"
#include "session.h"

namespace netease_scrobble {

namespace {

struct Ctx {
	std::string token, csrf, dev_id, osver, channel;
};

long long now_ms() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
}

std::map<std::string, std::string> parse_cookie(const std::string & header) {
	std::map<std::string, std::string> out;
	size_t pos = 0;
	while (pos < header.size()) {
		size_t semi = header.find(';', pos);
		if (semi == std::string::npos) semi = header.size();
		std::string piece = header.substr(pos, semi - pos);
		pos = semi + 1;
		while (!piece.empty() && (piece.front() == ' ' || piece.front() == '\t')) piece.erase(piece.begin());
		while (!piece.empty() && (piece.back() == ' ' || piece.back() == '\t')) piece.pop_back();
		const size_t eq = piece.find('=');
		if (eq == std::string::npos || eq == 0) continue;
		out[piece.substr(0, eq)] = piece.substr(eq + 1);   // 不做 URL decode（MUSIC_U 里的 + 不能变空格）
	}
	return out;
}

Ctx build_ctx() {
	Ctx c;
	const auto jar = parse_cookie(netease::Session::instance().cookie_header());
	auto get = [&jar](const char * k) -> std::string {
		auto it = jar.find(k);
		return it == jar.end() ? std::string() : it->second;
	};
	c.token = get("MUSIC_U");
	c.csrf = get("__csrf");
	c.dev_id = get("deviceId");
	c.osver = get("osver");
	c.channel = get("channel");
	return c;
}

// 与 Node 的 encodeURIComponent 基本一致（保留 A-Z a-z 0-9 - _ . ! ~ * ' ( )）。
std::string enc_component(const std::string & s) {
	static const char * kHex = "0123456789ABCDEF";
	std::string out;
	for (unsigned char ch : s) {
		const bool keep = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
			(ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' ||
			ch == '!' || ch == '~' || ch == '*' || ch == '\'' || ch == '(' || ch == ')';
		if (keep) {
			out.push_back(static_cast<char>(ch));
		} else {
			out.push_back('%');
			out.push_back(kHex[ch >> 4]);
			out.push_back(kHex[ch & 0xf]);
		}
	}
	return out;
}

// 实测：eapi weblog 用这套 osx 身份才入账（Windows 客户端身份不认）。
struct WebHeader {
	std::string osver = "15.5";
	std::string deviceId;
	std::string os = "osx";
	std::string appver = "3.1.10.5100";
	std::string versioncode = "140";
	std::string mobilename;
	std::string buildver;
	std::string resolution = "1920x1080";
	std::string csrf;
	std::string channel = "netease";
	std::string requestId;
	std::string MUSIC_U;
};

WebHeader make_header(const Ctx & c) {
	WebHeader h;
	h.deviceId = c.dev_id;
	h.csrf = c.csrf;
	const long long ms = now_ms();
	const std::string now = std::to_string(ms);
	h.buildver = now.substr(0, 10);
	char buf[8];
	std::snprintf(buf, sizeof(buf), "%04u", static_cast<unsigned>((ms / 7 + 13) % 1000));
	h.requestId = now + "_" + buf;
	h.MUSIC_U = c.token;
	return h;
}

std::string header_to_json(const WebHeader & h) {
	std::vector<std::pair<std::string, std::string>> kv = {
		{ "osver", h.osver }, { "deviceId", h.deviceId }, { "os", h.os }, { "appver", h.appver },
		{ "versioncode", h.versioncode }, { "mobilename", h.mobilename }, { "buildver", h.buildver },
		{ "resolution", h.resolution }, { "__csrf", h.csrf }, { "channel", h.channel },
		{ "requestId", h.requestId }, { "MUSIC_U", h.MUSIC_U },
	};
	std::string out = "{";
	for (size_t i = 0; i < kv.size(); ++i) {
		if (i) out += ",";
		out += "\"" + kv[i].first + "\":\"" + netease::json::escape(kv[i].second) + "\"";
	}
	out += "}";
	return out;
}

std::string header_to_cookie(const WebHeader & h) {
	std::vector<std::pair<std::string, std::string>> kv = {
		{ "osver", h.osver }, { "deviceId", h.deviceId }, { "os", h.os }, { "appver", h.appver },
		{ "versioncode", h.versioncode }, { "mobilename", h.mobilename }, { "buildver", h.buildver },
		{ "resolution", h.resolution }, { "__csrf", h.csrf }, { "channel", h.channel },
		{ "requestId", h.requestId }, { "MUSIC_U", h.MUSIC_U },
	};
	std::string out;
	for (size_t i = 0; i < kv.size(); ++i) {
		if (i) out += "; ";
		out += enc_component(kv[i].first) + "=" + enc_component(kv[i].second);
	}
	return out;
}

std::string mac_user_agent() {
	return "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) "
		"Chrome/124.0.0.0 Safari/537.36";
}

bool send_log(const Ctx & c, const char * action, const std::string & inner_json) {
	const WebHeader h = make_header(c);
	const std::string logs = std::string("[{\"action\":\"") + action + "\",\"json\":" + inner_json + "}]";
	const std::string data = "{\"logs\":\"" + netease::json::escape(logs) +
		"\",\"e_r\":false,\"header\":" + header_to_json(h) + "}";

	std::string params;
	std::string error;
	if (!netease::eapi_encrypt("/api/feedback/weblog", data, params, &error)) {
		netease_log::write(std::string("foo_netease [scrobble] eapi 加密失败：") + error);
		return false;
	}
	// 参考实现（以及实测脚本）传的是大写十六进制；核心层的 eapi_encrypt 输出小写。
	// clientlog 网关对参数大小写敏感（小写会回 HTTP 200 空响应体），这里转大写。
	for (char & ch : params) {
		if (ch >= 'a' && ch <= 'f') ch = static_cast<char>(ch - 'a' + 'A');
	}

	netease::HttpRequestOptions options;
	options.timeout_ms = 20000;
	options.headers.push_back({ "Content-Type", "application/x-www-form-urlencoded" });
	options.headers.push_back({ "Referer", "https://music.163.com/" });
	options.headers.push_back({ "User-Agent", mac_user_agent() });
	options.headers.push_back({ "Accept", "*/*" });
	options.headers.push_back({ "Cookie", header_to_cookie(h) });
	options.abort_requested = [] { return false; };

	netease::CookieJar empty_jar;
	const netease::HttpResult http = netease::http_post_form(
		"https://clientlog.music.163.com/eapi/feedback/weblog", "params=" + params, empty_jar, options);
	if (!http.ok) {
		netease_log::write(std::string("foo_netease [scrobble] ") + action + " 网络失败：" + http.error);
		return false;
	}
	if (http.response.status < 200 || http.response.status >= 300) {
		netease_log::write(std::string("foo_netease [scrobble] ") + action + " HTTP " +
			std::to_string(http.response.status) + "：" + http.response.body.substr(0, 200));
		return false;
	}
	netease::json::Value v;
	std::string parse_error;
	if (!netease::json::Value::parse(http.response.body, v, &parse_error)) {
		netease_log::write(std::string("foo_netease [scrobble] ") + action + " 响应不是 JSON（HTTP " +
			std::to_string(http.response.status) + "，长度 " + std::to_string(http.response.body.size()) + "）：" + http.response.body.substr(0, 200));
		return false;
	}
	const netease::json::Value * code = v.find("code");
	if (!code || code->as_int64() != 200) {
		netease_log::write(std::string("foo_netease [scrobble] ") + action + " 返回非 200：" +
			http.response.body.substr(0, 200));
		return false;
	}
	return true;
}

struct Job {
	int64_t id = 0;
	int64_t duration = 0;
	int64_t played = 0;
	std::string end;
	std::string level;
	int bitrate = 320;
};

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<Job> g_queue;
bool g_running = false;

void worker() {
	for (;;) {
		Job job;
		{
			std::lock_guard<std::mutex> lock(g_mu);
			if (g_queue.empty()) { g_running = false; g_cv.notify_all(); return; }
			job = std::move(g_queue.front());
			g_queue.pop_front();
		}
		const Ctx c = build_ctx();
		if (c.token.empty()) continue;

		const std::string sid = std::to_string(job.id);
		const std::string content = "id=0";
		const std::string base = "{\"id\":\"" + sid + "\",\"type\":\"song\",\"mainsite\":\"1\","
			"\"mainsiteWeb\":\"1\",\"content\":\"" + content + "\"}";
		const std::string play = "{\"id\":\"" + sid + "\",\"type\":\"song\",\"mainsite\":\"1\","
			"\"mainsiteWeb\":\"1\",\"content\":\"" + content + "\",\"download\":0,"
			"\"end\":\"" + netease::json::escape(job.end) + "\",\"sourceId\":\"0\","
			"\"time\":" + std::to_string(job.played) + ",\"wifi\":0,\"source\":\"list\"}";

		if (std::getenv("FOO_NETEASE_SCROBBLE_DEBUG")) {
			netease_log::write("foo_netease [scrobble-debug] id=" + sid + " end=" + job.end +
				" played=" + std::to_string(job.played) + " dur=" + std::to_string(job.duration) +
				" level=" + job.level + " bitrate=" + std::to_string(job.bitrate));
		}

		if (const char * stall = std::getenv("FOO_NETEASE_SCROBBLE_STALL_MS")) {
			const int ms = std::atoi(stall);
			if (ms > 0) ::Sleep(static_cast<DWORD>(ms));
		}
		const bool ok_start = send_log(c, "startplay", base);
		const bool ok_play = send_log(c, "play", play);
		if (ok_start && ok_play) {
			netease_log::write("foo_netease [scrobble] 已同步到账号最近播放 id=" + sid +
				"（听了 " + std::to_string(job.played) + " 秒，end=" + job.end + "）");
		} else {
			netease_log::write("foo_netease [scrobble] 同步失败 id=" + sid +
				"（startplay=" + (ok_start ? "成功" : "失败") + "，play=" + (ok_play ? "成功" : "失败") + "）");
		}
	}
}

} // namespace

bool available() {
	const auto jar = parse_cookie(netease::Session::instance().cookie_header());
	auto it = jar.find("MUSIC_U");
	return it != jar.end() && !it->second.empty();
}

void report_played(int64_t song_id, const std::string & level, int bitrate_kbps, int64_t duration_sec,
	int64_t played_sec, const char * end) {
	if (song_id <= 0) return;
	const Ctx c = build_ctx();
	if (c.token.empty()) return;
	if (played_sec < 0) played_sec = 0;
	if (duration_sec > 0 && played_sec > duration_sec) played_sec = duration_sec;
	Job job;
	job.id = song_id;
	job.duration = duration_sec;
	job.played = played_sec;
	job.end = end ? end : "ui";
	job.level = level;
	job.bitrate = bitrate_kbps;
	std::lock_guard<std::mutex> lock(g_mu);
	g_queue.push_back(std::move(job));
	if (g_running) return;
	g_running = true;
	fb2k::splitTask([] { worker(); });
}

size_t pending() {
	std::lock_guard<std::mutex> lock(g_mu);
	return g_queue.size();
}

void wait_idle(int timeout_ms) {
	std::unique_lock<std::mutex> lock(g_mu);
	g_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0),
		[] { return !g_running && g_queue.empty(); });
}

} // namespace netease_scrobble

