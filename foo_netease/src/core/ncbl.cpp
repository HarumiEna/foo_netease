#include "core/ncbl.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "core/http.h"
#include "core/json.h"
#include "core/text.h"

#pragma comment(lib, "bcrypt.lib")

namespace netease {
namespace ncbl {

namespace {

const char * kClientLog3 = "https://clientlog3.music.163.com";
const char * kFallbackHost = "https://music.163.com";
const char * kUploadPath = "/api/clientlog/encrypt/upload?multiupload=true";

bool random_bytes(void * dst, size_t n) {
	if (n == 0) return true;
	return BCryptGenRandom(nullptr, static_cast<PUCHAR>(dst), static_cast<ULONG>(n),
		BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

std::string random_hex(size_t bytes) {
	std::string raw(bytes, '\0');
	if (!random_bytes(raw.data(), bytes)) {
		// 极不可能失败；退回一个可用的伪随机序列。
		for (size_t i = 0; i < bytes; ++i) raw[i] = static_cast<char>((i * 73 + 41) & 0xff);
	}
	return hex_encode(reinterpret_cast<const uint8_t *>(raw.data()), raw.size());
}

uint32_t read_le32(const uint8_t * p) {
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
		(static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void append_le16(std::string & out, uint16_t v) {
	out.push_back(static_cast<char>(v & 0xff));
	out.push_back(static_cast<char>((v >> 8) & 0xff));
}

void append_le32(std::string & out, uint32_t v) {
	out.push_back(static_cast<char>(v & 0xff));
	out.push_back(static_cast<char>((v >> 8) & 0xff));
	out.push_back(static_cast<char>((v >> 16) & 0xff));
	out.push_back(static_cast<char>((v >> 24) & 0xff));
}

// ---------------- ChaCha20 ----------------
uint32_t rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

void chacha_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]) {
	uint32_t state[16];
	state[0] = 0x61707865u;
	state[1] = 0x3320646eu;
	state[2] = 0x79622d32u;
	state[3] = 0x6b206574u;
	for (int i = 0; i < 8; ++i) {
		const uint8_t * p = key + i * 4;
		state[4 + i] = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
			(static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
	}
	state[12] = counter;
	state[13] = static_cast<uint32_t>(nonce[0]) | (static_cast<uint32_t>(nonce[1]) << 8) |
		(static_cast<uint32_t>(nonce[2]) << 16) | (static_cast<uint32_t>(nonce[3]) << 24);
	state[14] = static_cast<uint32_t>(nonce[4]) | (static_cast<uint32_t>(nonce[5]) << 8) |
		(static_cast<uint32_t>(nonce[6]) << 16) | (static_cast<uint32_t>(nonce[7]) << 24);
	state[15] = static_cast<uint32_t>(nonce[8]) | (static_cast<uint32_t>(nonce[9]) << 8) |
		(static_cast<uint32_t>(nonce[10]) << 16) | (static_cast<uint32_t>(nonce[11]) << 24);
	uint32_t w[16];
	std::memcpy(w, state, sizeof(w));
	auto qr = [](uint32_t & a, uint32_t & b, uint32_t & c, uint32_t & d) {
		a += b; d ^= a; d = rotl32(d, 16);
		c += d; b ^= c; b = rotl32(b, 12);
		a += b; d ^= a; d = rotl32(d, 8);
		c += d; b ^= c; b = rotl32(b, 7);
	};
	for (int i = 0; i < 10; ++i) {
		qr(w[0], w[4], w[8], w[12]);
		qr(w[1], w[5], w[9], w[13]);
		qr(w[2], w[6], w[10], w[14]);
		qr(w[3], w[7], w[11], w[15]);
		qr(w[0], w[5], w[10], w[15]);
		qr(w[1], w[6], w[11], w[12]);
		qr(w[2], w[7], w[8], w[13]);
		qr(w[3], w[4], w[9], w[14]);
	}
	for (int i = 0; i < 16; ++i) {
		const uint32_t v = w[i] + state[i];
		out[i * 4] = static_cast<uint8_t>(v & 0xff);
		out[i * 4 + 1] = static_cast<uint8_t>((v >> 8) & 0xff);
		out[i * 4 + 2] = static_cast<uint8_t>((v >> 16) & 0xff);
		out[i * 4 + 3] = static_cast<uint8_t>((v >> 24) & 0xff);
	}
}

std::string chacha20(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
	const std::string & data) {
	std::string out(data.size(), '\0');
	for (size_t off = 0; off < data.size(); off += 64) {
		uint8_t ks[64];
		chacha_block(key, counter + static_cast<uint32_t>(off >> 6), nonce, ks);
		const size_t end = (std::min)(off + 64, data.size());
		for (size_t i = off; i < end; ++i) {
			out[i] = static_cast<char>(static_cast<uint8_t>(data[i]) ^ ks[i - off]);
		}
	}
	return out;
}

// ---------------- 256 位无符号整数（8 个 32 位分肢，小端） ----------------
struct U256 {
	uint32_t w[8];
};

U256 from_be32(const uint8_t b[32]) {
	U256 x{};
	for (int i = 0; i < 8; ++i) {
		const int o = 31 - i * 4;
		x.w[i] = static_cast<uint32_t>(b[o]) | (static_cast<uint32_t>(b[o - 1]) << 8) |
			(static_cast<uint32_t>(b[o - 2]) << 16) | (static_cast<uint32_t>(b[o - 3]) << 24);
	}
	return x;
}

void to_be32(const U256 & x, uint8_t out[32]) {
	for (int i = 0; i < 8; ++i) {
		const int o = 31 - i * 4;
		out[o] = static_cast<uint8_t>(x.w[i] & 0xff);
		out[o - 1] = static_cast<uint8_t>((x.w[i] >> 8) & 0xff);
		out[o - 2] = static_cast<uint8_t>((x.w[i] >> 16) & 0xff);
		out[o - 3] = static_cast<uint8_t>((x.w[i] >> 24) & 0xff);
	}
}

bool ge(const U256 & a, const U256 & b) {
	for (int i = 7; i >= 0; --i) {
		if (a.w[i] != b.w[i]) return a.w[i] > b.w[i];
	}
	return true;
}

void sub_in_place(U256 & a, const U256 & b) {
	uint64_t borrow = 0;
	for (int i = 0; i < 8; ++i) {
		const uint64_t sub = static_cast<uint64_t>(b.w[i]) + borrow;
		if (static_cast<uint64_t>(a.w[i]) < sub) {
			a.w[i] = static_cast<uint32_t>(static_cast<uint64_t>(a.w[i]) + (1ULL << 32) - sub);
			borrow = 1;
		} else {
			a.w[i] = static_cast<uint32_t>(static_cast<uint64_t>(a.w[i]) - sub);
			borrow = 0;
		}
	}
}

void mul(const U256 & a, const U256 & b, uint32_t out[16]) {
	uint32_t tmp[16] = {};
	for (int i = 0; i < 8; ++i) {
		uint64_t carry = 0;
		for (int j = 0; j < 8; ++j) {
			const uint64_t cur = static_cast<uint64_t>(tmp[i + j]) +
				static_cast<uint64_t>(a.w[i]) * b.w[j] + carry;
			tmp[i + j] = static_cast<uint32_t>(cur & 0xffffffffULL);
			carry = cur >> 32;
		}
		tmp[i + 8] = static_cast<uint32_t>(carry);
	}
	std::memcpy(out, tmp, sizeof(tmp));
}

U256 mod(const uint32_t prod[16], const U256 & n) {
	U256 r{};
	for (int bit = 511; bit >= 0; --bit) {
		uint64_t carry = (prod[bit >> 5] >> (bit & 31)) & 1u;
		for (int i = 0; i < 8; ++i) {
			const uint64_t t = r.w[i];
			r.w[i] = static_cast<uint32_t>((t << 1) | carry);
			carry = t >> 31;
		}
		if (carry || ge(r, n)) sub_in_place(r, n);
	}
	return r;
}

U256 mul_mod(const U256 & a, const U256 & b, const U256 & n) {
	uint32_t prod[16];
	mul(a, b, prod);
	return mod(prod, n);
}

U256 mod_pow(U256 base, uint64_t exp, const U256 & n) {
	U256 result{};
	result.w[0] = 1;
	while (exp) {
		if (exp & 1) result = mul_mod(result, base, n);
		base = mul_mod(base, base, n);
		exp >>= 1;
	}
	return result;
}

const uint8_t * rsa_modulus_be() {
	// 256 位模数（与社区 NCBL 实现一致；参考 util/ncbl.js 的 RSA_N）。
	static const char * kHex =
		"fd90bd466ff9bc8a3fec2fbcf263b90d5c564879fa5d7aab89b31c1d5cb4139d";
	static uint8_t bytes[32];
	static bool ready = false;
	if (!ready) {
		for (int i = 0; i < 32; ++i) {
			auto hexv = [](char c) -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return c - 'a' + 10;
				if (c >= 'A' && c <= 'F') return c - 'A' + 10;
				return 0;
			};
			bytes[i] = static_cast<uint8_t>((hexv(kHex[i * 2]) << 4) | hexv(kHex[i * 2 + 1]));
		}
		ready = true;
	}
	return bytes;
}

std::string rsa_wrap_impl(const uint8_t key_a[32]) {
	const U256 n = from_be32(rsa_modulus_be());
	const U256 m = from_be32(key_a);
	const U256 c = mod_pow(m, 65537, n);
	uint8_t out[32];
	to_be32(c, out);
	return std::string(reinterpret_cast<const char *>(out), 32);
}

} // namespace

std::string rsa_wrap_key(const std::string & key32) {
	if (key32.size() != 32) return std::string();
	return rsa_wrap_impl(reinterpret_cast<const uint8_t *>(key32.data()));
}

std::string zstd_raw_frame(const std::string & data) {
	std::string out;
	out.reserve(data.size() + 32);
	// 魔数 0xFD2FB528 小端
	out.push_back(static_cast<char>(0x28)); out.push_back(static_cast<char>(0xb5)); out.push_back(static_cast<char>(0x2f)); out.push_back(static_cast<char>(0xfd));
	const size_t n = data.size();
	if (n <= 255) {
		out.push_back(static_cast<char>(0x20));            // Single_Segment=1, FCS_Field_Size=0 → 1 字节内容长度
		out.push_back(static_cast<char>(n));
	} else if (n <= 65535 + 256) {
		out.push_back(static_cast<char>(0x60));            // Single_Segment=1, FCS_Field_Size=1 → 2 字节（值 = 长度 - 256）
		append_le16(out, static_cast<uint16_t>(n - 256));
	} else {
		out.push_back(static_cast<char>(0xA0));            // Single_Segment=1, FCS_Field_Size=2 → 4 字节
		append_le32(out, static_cast<uint32_t>(n));
	}
	if (n == 0) {
		// 一个 last raw block，长度 0
		out.push_back(static_cast<char>(0x01)); out.push_back(static_cast<char>(0x00)); out.push_back(static_cast<char>(0x00));
		return out;
	}
	const size_t kMaxBlock = 131072;
	for (size_t off = 0; off < n; off += kMaxBlock) {
		const size_t len = (std::min)(kMaxBlock, n - off);
		const bool last = (off + len >= n);
		const uint32_t header = (static_cast<uint32_t>(len) << 3) | (last ? 1u : 0u);
		out.push_back(static_cast<char>(header & 0xff));
		out.push_back(static_cast<char>((header >> 8) & 0xff));
		out.push_back(static_cast<char>((header >> 16) & 0xff));
		out.append(data, off, len);
	}
	return out;
}

bool encrypt_with_fixed(const std::string & meta_json, const std::string & body,
	const std::string & key_a, const std::string & uuid16, uint16_t base_seq,
	std::string & out, std::string * error) {
	if (key_a.size() != 32) {
		if (error) *error = "keyA 长度必须是 32";
		return false;
	}
	if (uuid16.size() != 16) {
		if (error) *error = "uuid 长度必须是 16";
		return false;
	}
	uint8_t keyA[32];
	std::memcpy(keyA, key_a.data(), 32);
	if (keyA[0] >= 0xa3) keyA[0] = 0xa2;   // 与参考实现一致

	const std::string keyB = rsa_wrap_impl(keyA);
	if (keyB.size() != 32) {
		if (error) *error = "RSA 包装失败";
		return false;
	}

	const uint8_t * uuid = reinterpret_cast<const uint8_t *>(uuid16.data());
	uint8_t nonce[12];
	std::memcpy(nonce, uuid, 12);
	const uint32_t counter = read_le32(uuid + 12) >> 2;

	const std::string meta_cipher = chacha20(reinterpret_cast<const uint8_t *>(keyB.data()),
		counter, nonce, meta_json);

	std::string meta_block;
	append_le16(meta_block, 0x4343);
	append_le16(meta_block, static_cast<uint16_t>(meta_cipher.size()));
	meta_block += meta_cipher;

	const uint32_t header_len = static_cast<uint32_t>(70 + meta_block.size());
	const std::string compressed = zstd_raw_frame(body);

	std::string trailing;
	uint32_t seq = base_seq;
	const size_t kMaxFrame = 0x8000;
	for (size_t off = 0; off < compressed.size() || off == 0; off += kMaxFrame) {
		const std::string slice = compressed.substr(off, kMaxFrame);
		const std::string cipher = chacha20(keyA, counter, nonce, slice);
		append_le16(trailing, static_cast<uint16_t>(cipher.size()));
		append_le32(trailing, seq);
		trailing += cipher;
		++seq;
		if (compressed.empty()) break;
	}
	const uint32_t last_seq = seq - 1;

	std::string header;
	header.reserve(70);
	header += "NCBL";
	append_le32(header, 3);
	append_le16(header, static_cast<uint16_t>(header_len));
	header.append(uuid16);
	header += keyB;
	append_le32(header, base_seq);
	append_le32(header, last_seq);
	append_le32(header, static_cast<uint32_t>(trailing.size()));

	out = header;
	out += meta_block;
	out += trailing;
	return true;
}

bool encrypt(const std::string & meta_json, const std::string & body,
	std::string & out, std::string * error) {
	uint8_t keyA[32];
	if (!random_bytes(keyA, sizeof(keyA))) {
		if (error) *error = "生成随机密钥失败";
		return false;
	}
	if (keyA[0] >= 0xa3) keyA[0] = 0xa2;
	uint8_t uuid[16];
	if (!random_bytes(uuid, sizeof(uuid))) {
		if (error) *error = "生成随机 UUID 失败";
		return false;
	}
	uuid[6] = static_cast<uint8_t>((uuid[6] & 0x0f) | 0x40);
	uuid[8] = static_cast<uint8_t>((uuid[8] & 0x3f) | 0x80);
	uint8_t seqb[2];
	if (!random_bytes(seqb, sizeof(seqb))) {
		if (error) *error = "生成随机序号失败";
		return false;
	}
	const uint16_t base_seq = static_cast<uint16_t>(seqb[0] | (seqb[1] << 8));
	return encrypt_with_fixed(meta_json, body,
		std::string(reinterpret_cast<const char *>(keyA), 32),
		std::string(reinterpret_cast<const char *>(uuid), 16), base_seq, out, error);
}

namespace {

bool upload_once(const std::string & base_url, const std::string & meta_json,
	const std::string & cookie_header, const std::string & user_agent,
	const std::string & body, const std::string & file_name, const std::string & boundary,
	std::string & out_error, bool & got_response) {
	got_response = false;
	std::string payload;
	std::string enc_error;
	if (!encrypt(meta_json, body, payload, &enc_error)) {
		out_error = enc_error;
		return false;
	}
	std::string multipart;
	multipart += "--" + boundary + "\r\n";
	multipart += "Content-Disposition: form-data; name=\"file\"; filename=\"" + file_name + "\"\r\n";
	multipart += "Content-Type: multipart/form-data\r\n\r\n";
	multipart += payload;
	multipart += "\r\n--" + boundary + "--\r\n";

	HttpRequestOptions options;
	options.timeout_ms = 30000;
	options.headers.push_back({ "Content-Type", "multipart/form-data; boundary=" + boundary });
	options.headers.push_back({ "Referer", "https://music.163.com/di" });
	options.headers.push_back({ "User-Agent", user_agent });
	options.headers.push_back({ "Accept-Language", "zh-CN,zh;q=0.8" });
	options.abort_requested = [] { return false; };

	CookieJar jar;
	jar.deserialize(cookie_header);
	const HttpResult http = http_post_form(base_url + kUploadPath, multipart, jar, options);
	if (!http.ok) {
		out_error = http.error;
		return false;
	}
	got_response = true;
	if (http.response.status < 200 || http.response.status >= 300) {
		out_error = "HTTP " + std::to_string(http.response.status) + "：" +
			http.response.body.substr(0, 200);
		return false;
	}
	json::Value v;
	std::string parse_error;
	if (!json::Value::parse(http.response.body, v, &parse_error)) {
		out_error = "响应不是合法 JSON：" + parse_error + "（" + http.response.body.substr(0, 160) + "）";
		return false;
	}
	const json::Value * code = v.find("code");
	if (!code || code->as_int64() != 200) {
		out_error = "code!=" + (code ? code->as_string() : std::string("null")) +
			"：" + http.response.body.substr(0, 200);
		return false;
	}
	const json::Value * data = v.find("data");
	const json::Value * files = data ? data->find("successfiles") : nullptr;
	bool found = false;
	if (files && files->is_array()) {
		for (size_t i = 0; i < files->size(); ++i) {
			if (files->at(i) && files->at(i)->as_string() == file_name) { found = true; break; }
		}
	}
	if (!found) {
		out_error = "successfiles 未包含本次文件名：" + http.response.body.substr(0, 200);
		return false;
	}
	return true;
}

} // namespace

bool upload(const std::string & meta_json, const std::string & cookie_header,
	const std::string & user_agent, const std::string & body,
	std::string * error) {
	const std::string boundary = random_hex(16);
	// 参考实现：op_<5位随机>_0_<uint32 随机>
	uint8_t r[6] = {};
	random_bytes(r, sizeof(r));
	const uint32_t a = static_cast<uint32_t>(r[0]) | (static_cast<uint32_t>(r[1]) << 8) |
		(static_cast<uint32_t>(r[2]) << 16);
	const uint32_t b = static_cast<uint32_t>(r[3]) | (static_cast<uint32_t>(r[4]) << 8) |
		(static_cast<uint32_t>(r[5]) << 16);
	const uint32_t num1 = 10000 + (a % 90000);
	const uint32_t num2 = (b % 4294967294u) + 1;
	const std::string file_name = "op_" + std::to_string(num1) + "_0_" + std::to_string(num2);

	std::string err;
	bool got_response = false;
	if (upload_once(kClientLog3, meta_json, cookie_header, user_agent, body, file_name,
			boundary, err, got_response)) {
		return true;
	}
	if (got_response) {
		if (error) *error = err;
		return false;
	}
	std::string err2;
	bool got2 = false;
	if (upload_once(kFallbackHost, meta_json, cookie_header, user_agent, body, file_name,
			boundary, err2, got2)) {
		return true;
	}
	if (error) *error = "clientlog3: " + err + "；music.163.com: " + err2;
	return false;
}

}
}

