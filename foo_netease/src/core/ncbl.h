#pragma once
// foo_netease —— NCBL v3 日志文件（官方 Windows 客户端播放上报格式）。
//
// 参考 NeteaseCloudMusicApiEnhanced util/ncbl.js（NCBL v3 / ChaCha20 / 256 位 RSA 包装密钥 /
// Zstandard 原始块帧）。不依赖第三方库：ChaCha20 与 256 位模幂自己实现（32 位分肢，x86/x64 通用），
// Zstd 只输出「原始块帧」（不压缩，合法 Zstandard 帧，官方服务端认，已用 Node 24 的解码器验证）。
//
// 说明：官方旧接口（weapi/eapi /feedback/weblog 的 startplay/play）虽然仍返回 code=200，
// 但已不再计入账号「最近播放」；NCBL 上传（clientlog3）实测可入账。

#include <cstdint>
#include <string>

namespace netease {
namespace ncbl {

// 生成 Zstandard 原始块帧（不做压缩，仅套合法帧格式）。
std::string zstd_raw_frame(const std::string & data);

// 用固定随机参数构造一份 NCBL 文件（自检与 Node 参考实现逐字节比对用）。
// key_a 必须是 32 字节；uuid16 必须是 16 字节（调用方负责设置 UUID 版本位）。
bool encrypt_with_fixed(const std::string & meta_json, const std::string & body,
	const std::string & key_a, const std::string & uuid16, uint16_t base_seq,
	std::string & out, std::string * error);

// 随机生成 keyA / uuid / baseSeq，构造一份 NCBL 文件。
bool encrypt(const std::string & meta_json, const std::string & body,
	std::string & out, std::string * error);

// 上传一份日志到 clientlog3.music.163.com/api/clientlog/encrypt/upload?multiupload=true；
// 只有「没收到回应」（连接失败/超时）才退回 music.163.com 同一路径。
// 成功判定：HTTP 2xx、code==200 且 data.successfiles 包含本次生成的文件名。
bool upload(const std::string & meta_json, const std::string & cookie_header,
	const std::string & user_agent, const std::string & body,
	std::string * error);

// 自检用：把 32 字节密钥做 256 位 RSA 包装（返回 32 字节大端结果）。
std::string rsa_wrap_key(const std::string & key32);

}
}

