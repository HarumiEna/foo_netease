#pragma once
// foo_netease —— 本地缓存（歌曲音频 + 封面缩略图）。
//
// 目录结构：
//   <root>\songs\<id>_<音质>.<扩展名>   播放时顺带写下来的完整音频
//   <root>\covers\<id>_<尺寸>.img       按尺寸存下来的封面缩略图
//
// root 默认是 <profile>\foo_netease_cache，可在设置里改。
// 容量上限（MB）在设置里改；超出时删掉最久没访问的文件（LRU）。

#include <cstdint>
#include <string>

namespace netease_cache {

// 缓存根目录（设置里的目录；空则用默认目录）。
std::string root_dir();
std::string songs_dir();
std::string covers_dir();

// 按「歌曲 id + 音质」找已经缓存好的文件（扩展名不限）；找不到返回空。
std::string find_song(int64_t id, const std::string & level);

// 不区分音质：只要这首歌缓存过任意音质就返回它的文件（优先高音质）；没有返回空。
// 只用在「断网/网络失败」时的兜底：有网时仍坚持同音质缓存或同音质在线。
std::string find_song_any(int64_t id);

// 新缓存文件的目标路径：songs\<id>_<音质>.<ext>。
std::string song_path(int64_t id, const std::string & level, const std::string & ext);

// 封面缩略图的磁盘路径：covers\<id>_<尺寸>.img（尺寸 0 = 原图）。
std::string cover_path(int64_t id, int px);

// ---- 已缓存歌曲索引（歌曲 id → 这首歌有任意音质的缓存文件）----
// 启动/清理后重建；新缓存文件写完时增量登记。断网时用它判断当前播放列表里哪些歌能离线播。
void index_refresh();
void index_note_file(const std::string & path);
bool is_cached_song(int64_t id);

// 把旧缓存目录（songs/ 和 covers/）里已有的文件搬到当前缓存目录（目标已存在则保留目标）。
// 用户在设置里换了缓存目录、或从默认目录切到自定义目录时用，避免旧缓存失效。
void migrate_from(const std::string & old_root);
// 启动时调用：如果设置了自定义缓存目录，把默认目录（<profile>\foo_netease_cache）里的旧缓存搬过去。
void migrate_legacy_async();

// 更新访问时间（LRU 用：下次清理先删最久没动的）。
void touch(const std::string & path);

// 按容量上限清理（同步；放工作线程调）。
void maintain();
// 同上，异步；同一时间只跑一个。
void maintain_async();

} // namespace netease_cache

