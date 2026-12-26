#pragma once
// foo_netease —— 把播放记录同步到网易云账号「最近播放」。
//
// 实测结论（2026-12-26，真实账号）：
//   · 官方旧 weapi /feedback/weblog 返回 200 但不入账；
//   · NCBL 上传（clientlog3）返回 successfiles，但本账号最近播放/逐条记录都不出现；
//   · eapi /eapi/feedback/weblog（clientlog.music.163.com，osx 身份，startplay + play）
//     实测能进「最近播放」（约 10–25 秒后可见；end 用 playend 或 ui 都行）。
//
// 这里在每首歌播放结束/切走时把 startplay、play 两条按顺序发出去（带实际听秒数）。

#include <cstdint>
#include <string>

namespace netease_scrobble {

// 当前是否已登录（有 MUSIC_U 凭据）。
bool available();

// 一首歌播放结束 / 被切走 / 停止：把这次播放同步到账号最近播放。
// end 用 "playend"（自然播完）或 "ui"（手动切歌/停止）。
void report_played(int64_t song_id, const std::string & level, int bitrate_kbps, int64_t duration_sec,
	int64_t played_sec, const char * end);

// 队列中还没发完的条数（诊断用）。
size_t pending();

// 等待上报队列发完（最多等 timeout_ms 毫秒）。退出软件前调用，避免最后一条被进程退出截断。
void wait_idle(int timeout_ms);

} // namespace netease_scrobble

