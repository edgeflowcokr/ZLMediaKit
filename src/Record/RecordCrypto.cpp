/*
 * EdgeFlowAI: 공공판 녹화 I-프레임 암호화 — 계약은 RecordCrypto.h 머리말과 docs/RECORDING_ENCRYPTION_DESIGN.md §11.
 */

#include "RecordCrypto.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <sstream>
#include "Common/config.h"
#include "Network/sockutil.h"
#include "Util/File.h"
#include "Util/base64.h"
#include "Util/logger.h"
#include "Util/util.h"

#if defined(ENABLE_OPENSSL)
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

using namespace std;
using namespace toolkit;

namespace mediakit {
namespace recordcrypto {

void wipe(std::string &secret) {
    if (secret.empty()) return;
#if defined(ENABLE_OPENSSL)
    OPENSSL_cleanse(&secret[0], secret.size());
#else
    volatile char *p = &secret[0];
    for (size_t i = 0; i < secret.size(); ++i) p[i] = 0;
#endif
    secret.clear();
}

KeyMaterial::~KeyMaterial() { wipe(dek); }

bool available() {
#if defined(ENABLE_OPENSSL)
    return true;
#else
    return false;
#endif
}

bool isIrapNal(CodecId codec, uint8_t b) {
    switch (codec) {
        case CodecH264: return (b & 0x1F) == 5;
        case CodecH265: {
            const int type = (b >> 1) & 0x3F;
            return type >= 16 && type <= 21;
        }
        default: return false;
    }
}

size_t nalHeaderSize(CodecId codec) {
    switch (codec) {
        case CodecH264: return 1;
        case CodecH265: return 2;
        default: return 0;
    }
}

std::string toHex(const uint8_t *data, size_t size) {
    static const char *digits = "0123456789abcdef";
    std::string out;
    out.resize(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out[i * 2] = digits[data[i] >> 4];
        out[i * 2 + 1] = digits[data[i] & 0x0F];
    }
    return out;
}

static int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool fromHex(const std::string &hex, std::string &out) {
    if (hex.size() % 2) return false;
    out.resize(hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = hexValue(hex[i * 2]), lo = hexValue(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<char>((hi << 4) | lo);
    }
    return true;
}

#if defined(ENABLE_OPENSSL)
// 128비트 빅엔디언 카운터에 n 블록을 더한다.
static void addCounter(uint8_t counter[kIvBytes], uint64_t n) {
    for (int i = kIvBytes - 1; i >= 0 && n; --i) {
        const uint64_t sum = static_cast<uint64_t>(counter[i]) + (n & 0xFF);
        counter[i] = static_cast<uint8_t>(sum);
        n = (n >> 8) + (sum >> 8);
    }
}
#endif

bool aesCtr(const std::string &key, const uint8_t *iv, uint64_t stream_offset, uint8_t *data, size_t size) {
#if defined(ENABLE_OPENSSL)
    if (key.size() != kKeyBytes) return false;
    if (!size) return true;
    uint8_t counter[kIvBytes];
    memcpy(counter, iv, kIvBytes);
    addCounter(counter, stream_offset / 16);
    const size_t skip = static_cast<size_t>(stream_offset % 16);

    std::unique_ptr<EVP_CIPHER_CTX, void (*)(EVP_CIPHER_CTX *)> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!ctx) return false;
    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_ctr(), nullptr, reinterpret_cast<const uint8_t *>(key.data()), counter) != 1)
        return false;
    int len = 0;
    if (skip) {
        // 블록 중간에서 시작: 앞 skip 바이트 키스트림을 버린다.
        uint8_t discard[16] = {};
        if (EVP_EncryptUpdate(ctx.get(), discard, &len, discard, static_cast<int>(skip)) != 1) return false;
    }
    size_t done = 0;
    while (done < size) {
        const int chunk = static_cast<int>((std::min)(size - done, static_cast<size_t>(1 << 30)));
        if (EVP_EncryptUpdate(ctx.get(), data + done, &len, data + done, chunk) != 1 || len != chunk) return false;
        done += static_cast<size_t>(chunk);
    }
    return true;
#else
    (void)key; (void)iv; (void)stream_offset; (void)data; (void)size;
    return false;
#endif
}

bool encryptSample(CodecId codec, const std::string &key, uint8_t *data, size_t size, uint64_t base_offset,
                   std::vector<Range> &out, std::string &err) {
    const size_t header = nalHeaderSize(codec);
    if (!header) return true; // 영상 H.264/H.265 외에는 대상 아님
    size_t pos = 0;
    while (pos < size) {
        if (size - pos < 4) {
            err = "NAL 길이 접두 잘림 pos=" + std::to_string(pos) + " size=" + std::to_string(size);
            return false;
        }
        const uint32_t nal_len = (uint32_t(data[pos]) << 24) | (uint32_t(data[pos + 1]) << 16) | (uint32_t(data[pos + 2]) << 8) | data[pos + 3];
        pos += 4;
        if (nal_len > size - pos) {
            err = "NAL 길이 초과 pos=" + std::to_string(pos) + " nal_len=" + std::to_string(nal_len) + " size=" + std::to_string(size);
            return false;
        }
        if (nal_len > header && isIrapNal(codec, data[pos])) {
            Range r;
            r.offset = base_offset + pos + header;
            r.length = nal_len - static_cast<uint32_t>(header);
#if defined(ENABLE_OPENSSL)
            if (RAND_bytes(r.iv.data(), static_cast<int>(kIvBytes)) != 1) {
                err = "IV 난수 생성 실패";
                return false;
            }
#endif
            if (!aesCtr(key, r.iv.data(), 0, data + pos + header, r.length)) {
                err = "AES-256-CTR 암호화 실패";
                return false;
            }
            out.push_back(r);
        }
        pos += nal_len;
    }
    return true;
}

std::string sha256Hex(const std::string &data) {
#if defined(ENABLE_OPENSSL)
    uint8_t md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_Digest(data.data(), data.size(), md, &len, EVP_sha256(), nullptr) != 1) return "";
    return toHex(md, len);
#else
    (void)data;
    return "";
#endif
}

#if defined(ENABLE_OPENSSL)
// HMAC-SHA256 을 EVP 다이제스트로 직접 만든다(HMAC_CTX 는 OpenSSL 3 에서 폐기 예고라 피함). key ≤ 64바이트 가정 아님 — 길면 해시.
class HmacSha256 {
public:
    explicit HmacSha256(const std::string &key) : _inner(EVP_MD_CTX_new(), EVP_MD_CTX_free), _outer(EVP_MD_CTX_new(), EVP_MD_CTX_free) {
        uint8_t block[64] = {};
        if (key.size() > sizeof(block)) {
            unsigned int len = 0;
            EVP_Digest(key.data(), key.size(), block, &len, EVP_sha256(), nullptr);
        } else {
            memcpy(block, key.data(), key.size());
        }
        uint8_t ipad[64], opad[64];
        for (int i = 0; i < 64; ++i) {
            ipad[i] = block[i] ^ 0x36;
            opad[i] = block[i] ^ 0x5c;
        }
        _ok = _inner && _outer && EVP_DigestInit_ex(_inner.get(), EVP_sha256(), nullptr) == 1
            && EVP_DigestUpdate(_inner.get(), ipad, sizeof(ipad)) == 1
            && EVP_DigestInit_ex(_outer.get(), EVP_sha256(), nullptr) == 1
            && EVP_DigestUpdate(_outer.get(), opad, sizeof(opad)) == 1;
        OPENSSL_cleanse(block, sizeof(block));
        OPENSSL_cleanse(ipad, sizeof(ipad));
        OPENSSL_cleanse(opad, sizeof(opad));
    }
    bool update(const void *data, size_t size) { return _ok && (_ok = EVP_DigestUpdate(_inner.get(), data, size) == 1); }
    bool final(std::string &hex) {
        uint8_t inner[EVP_MAX_MD_SIZE], md[EVP_MAX_MD_SIZE];
        unsigned int inner_len = 0, len = 0;
        if (!_ok || EVP_DigestFinal_ex(_inner.get(), inner, &inner_len) != 1 || EVP_DigestUpdate(_outer.get(), inner, inner_len) != 1
            || EVP_DigestFinal_ex(_outer.get(), md, &len) != 1) {
            return false;
        }
        hex = toHex(md, len);
        return true;
    }

private:
    std::unique_ptr<EVP_MD_CTX, void (*)(EVP_MD_CTX *)> _inner, _outer;
    bool _ok = false;
};
#endif

std::string hmacSha256Hex(const std::string &key, const std::string &data) {
#if defined(ENABLE_OPENSSL)
    HmacSha256 h(key);
    std::string hex;
    if (!h.update(data.data(), data.size()) || !h.final(hex)) return "";
    return hex;
#else
    (void)key; (void)data;
    return "";
#endif
}

bool hmacSha256File(const std::string &key, const std::string &path, std::string &hex_out, std::string &err) {
#if defined(ENABLE_OPENSSL)
    std::shared_ptr<FILE> fp(fopen(path.data(), "rb"), [](FILE *p) { if (p) fclose(p); });
    if (!fp) {
        err = "HMAC 대상 파일 열기 실패 path=" + path + " errno=" + std::to_string(errno);
        return false;
    }
    HmacSha256 h(key);
    std::vector<char> buf(256 * 1024);
    for (;;) {
        const size_t n = fread(buf.data(), 1, buf.size(), fp.get());
        if (n && !h.update(buf.data(), n)) {
            err = "HMAC 계산 실패";
            return false;
        }
        if (n < buf.size()) break;
    }
    if (ferror(fp.get())) {
        err = "HMAC 대상 파일 읽기 실패 path=" + path;
        return false;
    }
    if (!h.final(hex_out)) {
        err = "HMAC 계산 실패";
        return false;
    }
    return true;
#else
    (void)key; (void)path; (void)hex_out;
    err = "OpenSSL 없이 빌드됨";
    return false;
#endif
}

// ---------------- JSON(평평한 객체) ----------------

std::string jsonEscape(const std::string &value) {
    std::string out;
    out.reserve(value.size() + 2);
    for (unsigned char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char tmp[8];
                    snprintf(tmp, sizeof(tmp), "\\u%04x", c);
                    out += tmp;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

static void skipSpace(const std::string &s, size_t &i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
}

static void appendUtf8(std::string &out, uint32_t cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
}

static bool parseString(const std::string &s, size_t &i, std::string &out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c != '\\') { out += c; continue; }
        if (i >= s.size()) return false;
        c = s[i++];
        switch (c) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                if (i + 4 > s.size()) return false;
                uint32_t cp = 0;
                for (int k = 0; k < 4; ++k) {
                    const int v = hexValue(s[i++]);
                    if (v < 0) return false;
                    cp = (cp << 4) | static_cast<uint32_t>(v);
                }
                appendUtf8(out, cp);
                break;
            }
            default: return false;
        }
    }
    return false;
}

// 중첩 객체·배열을 문자열을 존중하며 건너뛴다.
static bool skipNested(const std::string &s, size_t &i) {
    int depth = 0;
    std::string dummy;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '"') {
            if (!parseString(s, i, dummy)) return false;
            continue;
        }
        if (c == '{' || c == '[') ++depth;
        else if (c == '}' || c == ']') {
            if (--depth == 0) { ++i; return true; }
        }
        ++i;
    }
    return false;
}

bool parseFlatJson(const std::string &text, std::map<std::string, std::string> &out) {
    size_t i = 0;
    skipSpace(text, i);
    if (i >= text.size() || text[i] != '{') return false;
    ++i;
    skipSpace(text, i);
    if (i < text.size() && text[i] == '}') return true;
    while (i < text.size()) {
        skipSpace(text, i);
        std::string key, value;
        if (!parseString(text, i, key)) return false;
        skipSpace(text, i);
        if (i >= text.size() || text[i] != ':') return false;
        ++i;
        skipSpace(text, i);
        if (i >= text.size()) return false;
        if (text[i] == '"') {
            if (!parseString(text, i, value)) return false;
            out[key] = value;
        } else if (text[i] == '{' || text[i] == '[') {
            if (!skipNested(text, i)) return false;
        } else {
            const size_t start = i;
            while (i < text.size() && text[i] != ',' && text[i] != '}' && text[i] != ' ' && text[i] != '\r' && text[i] != '\n' && text[i] != '\t') ++i;
            out[key] = text.substr(start, i - start);
        }
        skipSpace(text, i);
        if (i < text.size() && text[i] == ',') { ++i; continue; }
        if (i < text.size() && text[i] == '}') return true;
        return false;
    }
    return false;
}

// ---------------- 사이드카 ----------------

std::string sidecarPath(const std::string &mp4_path) { return mp4_path + ".efenc"; }

SidecarWriter::~SidecarWriter() { close(); }

bool SidecarWriter::open(const std::string &path, const std::string &key_id, const std::string &wrapped, std::string &err) {
    close();
    _path = path;
    // 날짜 폴더가 아직 없을 수 있다(조각마다 mp4 보다 사이드카를 먼저 연다) — create_file 이 상위 폴더를 만든다.
    _fp = toolkit::File::create_file(path, "wb");
    if (!_fp) {
        err = "사이드카 생성 실패 path=" + path + " errno=" + std::to_string(errno);
        return false;
    }
    return writeLine("{\"v\":1,\"alg\":\"aes-256-ctr\",\"key_id\":\"" + jsonEscape(key_id) + "\",\"wrapped\":\"" + jsonEscape(wrapped) + "\"}", err);
}

bool SidecarWriter::writeLine(const std::string &line, std::string &err) {
    if (!_fp) {
        err = "사이드카가 열려 있지 않음 path=" + _path;
        return false;
    }
    const std::string text = line + "\n";
    // 구간 기록이 mp4 샘플보다 먼저 디스크에 닿게 매 줄 비운다(IDR 마다 1회 — 초당 1회 안팎).
    if (fwrite(text.data(), 1, text.size(), _fp) != text.size() || fflush(_fp) != 0) {
        err = "사이드카 쓰기 실패 path=" + _path + " errno=" + std::to_string(errno);
        return false;
    }
    return true;
}

bool SidecarWriter::append(const std::vector<Range> &ranges, std::string &err) {
    if (ranges.empty()) return true;
    std::string lines;
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto &r = ranges[i];
        if (i) lines += "\n";
        lines += "{\"o\":" + std::to_string(r.offset) + ",\"l\":" + std::to_string(r.length) + ",\"iv\":\"" + toHex(r.iv.data(), r.iv.size()) + "\"}";
    }
    return writeLine(lines, err);
}

bool SidecarWriter::finish(const std::string &hmac_hex, std::string &err) {
    return writeLine("{\"end\":true,\"hmac\":\"" + hmac_hex + "\"}", err);
}

void SidecarWriter::close() {
    if (_fp) {
        if (fclose(_fp) != 0) WarnL << "[record-encrypt] 사이드카 닫기 실패 path=" << _path << " errno=" << errno;
        _fp = nullptr;
    }
}

bool readSidecar(const std::string &path, Sidecar &out, std::string &err) {
    // 상한: 300초 조각의 IDR 수백 건 수준이다. 비정상적으로 큰 사이드카는 거부(메모리 상한).
    static constexpr long kMaxSidecarBytes = 64L * 1024 * 1024;
    std::shared_ptr<FILE> fp(fopen(path.data(), "rb"), [](FILE *p) { if (p) fclose(p); });
    if (!fp) {
        err = "사이드카 열기 실패 path=" + path + " errno=" + std::to_string(errno);
        return false;
    }
    std::string text;
    char buf[64 * 1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp.get())) > 0) {
        text.append(buf, n);
        if ((long)text.size() > kMaxSidecarBytes) {
            err = "사이드카가 상한(64MiB)을 넘음 path=" + path;
            return false;
        }
    }
    out = Sidecar();
    size_t line_no = 0, start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        ++line_no;
        std::map<std::string, std::string> kv;
        if (!parseFlatJson(line, kv)) {
            // 녹화 중 정전이면 마지막 줄이 잘릴 수 있다 — 끝 줄만 관대하게 넘긴다.
            if (start >= text.size()) {
                WarnL << "[record-encrypt] 사이드카 마지막 줄 잘림(무시) path=" << path << " line=" << line_no;
                break;
            }
            err = "사이드카 JSON 형식 오류 path=" + path + " line=" + std::to_string(line_no);
            return false;
        }
        if (line_no == 1) {
            if (kv["v"] != "1" || kv["alg"] != "aes-256-ctr") {
                err = "사이드카 머리 형식·알고리즘 미지원 path=" + path + " v=" + kv["v"] + " alg=" + kv["alg"];
                return false;
            }
            out.key_id = kv["key_id"];
            out.wrapped = kv["wrapped"];
            continue;
        }
        if (kv.count("end")) {
            out.ended = kv["end"] == "true";
            out.hmac = kv["hmac"];
            continue;
        }
        Range r;
        std::string iv;
        try {
            r.offset = std::stoull(kv.at("o"));
            const auto length = std::stoull(kv.at("l"));
            if (length > 0xFFFFFFFFull) throw std::out_of_range("l");
            r.length = static_cast<uint32_t>(length);
        } catch (...) {
            err = "사이드카 구간 o/l 오류 path=" + path + " line=" + std::to_string(line_no);
            return false;
        }
        if (!fromHex(kv["iv"], iv) || iv.size() != kIvBytes) {
            err = "사이드카 구간 iv 오류 path=" + path + " line=" + std::to_string(line_no);
            return false;
        }
        memcpy(r.iv.data(), iv.data(), kIvBytes);
        out.ranges[r.offset] = r;
    }
    if (line_no == 0) {
        err = "빈 사이드카 path=" + path;
        return false;
    }
    return true;
}

bool decryptBuffer(const std::string &key, const Sidecar &sidecar, uint64_t offset, uint8_t *data, size_t size) {
    if (sidecar.ranges.empty() || !size) return true;
    const uint64_t end = offset + size;
    // offset 앞에서 시작해 걸쳐 들어오는 구간도 잡는다.
    auto it = sidecar.ranges.upper_bound(offset);
    if (it != sidecar.ranges.begin()) --it;
    for (; it != sidecar.ranges.end() && it->first < end; ++it) {
        const auto &r = it->second;
        const uint64_t r_end = r.offset + r.length;
        if (r_end <= offset) continue;
        const uint64_t from = (std::max)(offset, r.offset);
        const uint64_t to = (std::min)(end, r_end);
        if (!aesCtr(key, r.iv.data(), from - r.offset, data + (from - offset), static_cast<size_t>(to - from))) return false;
    }
    return true;
}

// ---------------- HTTP ----------------

static void closeSock(int fd) {
#if defined(_WIN32)
    toolkit::close(fd);
#else
    ::close(fd);
#endif
}

// 비밀 값(쿼리 secret)이 있어 URL 원문은 로그에 쓰지 않는다 — host:port/path 만.
static std::string redactUrl(const std::string &url) {
    const auto q = url.find('?');
    return q == std::string::npos ? url : url.substr(0, q) + "?<생략>";
}

bool httpPostJson(const std::string &url, const std::string &body, std::string &response, std::string &err, int timeout_ms) {
    static const std::string kScheme = "http://";
    if (url.compare(0, kScheme.size(), kScheme) != 0) {
        err = "키 API 는 http:// 만 지원(로컬 127.0.0.1 전용) url=" + redactUrl(url);
        return false;
    }
    const auto rest = url.substr(kScheme.size());
    const auto slash = rest.find('/');
    const std::string host_port = rest.substr(0, slash);
    const std::string path = slash == std::string::npos ? "/" : rest.substr(slash);
    std::string host = host_port;
    uint16_t port = 80;
    const auto colon = host_port.rfind(':');
    if (colon != std::string::npos && host_port.find(']') == std::string::npos) {
        host = host_port.substr(0, colon);
        port = static_cast<uint16_t>(atoi(host_port.substr(colon + 1).data()));
    }
    if (host.empty() || !port) {
        err = "키 API 주소 형식 오류 url=" + redactUrl(url);
        return false;
    }
    const int fd = SockUtil::connect(host.data(), port, false);
    if (fd < 0) {
        err = "키 API 연결 실패 url=" + redactUrl(url);
        return false;
    }
#if defined(_WIN32)
    DWORD tv = static_cast<DWORD>(timeout_ms);
#else
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
#endif
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));

    std::string req = "POST " + path + " HTTP/1.1\r\nHost: " + host_port + "\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
        + std::to_string(body.size()) + "\r\n\r\n" + body;
    size_t sent = 0;
    while (sent < req.size()) {
        const int n = static_cast<int>(::send(fd, req.data() + sent, static_cast<int>(req.size() - sent), 0));
        if (n <= 0) {
            closeSock(fd);
            wipe(req);
            err = "키 API 요청 전송 실패 url=" + redactUrl(url);
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    wipe(req);
    std::string raw;
    char buf[4096];
    for (;;) {
        const int n = static_cast<int>(::recv(fd, buf, sizeof(buf), 0));
        if (n <= 0) break; // 종료·시간 초과
        raw.append(buf, static_cast<size_t>(n));
        if (raw.size() > 1024 * 1024) break; // 응답 상한 1MiB
    }
    closeSock(fd);
    const auto header_end = raw.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        wipe(raw);
        err = "키 API 응답 없음·시간 초과 url=" + redactUrl(url);
        return false;
    }
    const std::string head = raw.substr(0, header_end);
    std::string payload = raw.substr(header_end + 4);
    wipe(raw);
    int status = 0;
    {
        const auto sp = head.find(' ');
        if (sp != std::string::npos) status = atoi(head.data() + sp + 1);
    }
    std::string lower = head;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char)tolower(c); });
    if (lower.find("transfer-encoding: chunked") != std::string::npos) {
        std::string decoded;
        size_t i = 0;
        for (;;) {
            const auto eol = payload.find("\r\n", i);
            if (eol == std::string::npos) break;
            const size_t chunk = strtoul(payload.substr(i, eol - i).data(), nullptr, 16);
            i = eol + 2;
            if (!chunk || i + chunk > payload.size()) break;
            decoded.append(payload, i, chunk);
            i += chunk + 2;
        }
        wipe(payload);
        payload.swap(decoded);
    } else {
        const auto cl = lower.find("content-length:");
        if (cl != std::string::npos) {
            const size_t len = strtoul(lower.data() + cl + 15, nullptr, 10);
            if (len < payload.size()) payload.resize(len);
        }
    }
    if (status < 200 || status >= 300) {
        wipe(payload);
        err = "키 API HTTP 상태 " + std::to_string(status) + " url=" + redactUrl(url);
        return false;
    }
    response.swap(payload);
    return true;
}

// ---------------- 키 API ----------------

static std::mutex s_hook_mutex;
static DataKeyHook s_data_key_hook;
static UnwrapHook s_unwrap_hook;

void setKeyHooksForTest(DataKeyHook data_key, UnwrapHook unwrap) {
    std::lock_guard<std::mutex> lock(s_hook_mutex);
    s_data_key_hook = std::move(data_key);
    s_unwrap_hook = std::move(unwrap);
}

static bool postKeyApi(const std::string &body, std::map<std::string, std::string> &kv, std::string &err) {
    GET_CONFIG(std::string, api, Record::kEncryptKeyApi);
    if (api.empty()) {
        err = "[record] encryptKeyApi 비어 있음";
        return false;
    }
    std::string response;
    if (!httpPostJson(api, body, response, err)) return false;
    const bool parsed = parseFlatJson(response, kv);
    wipe(response);
    if (!parsed) {
        err = "키 API 응답 JSON 형식 오류";
        return false;
    }
    if (kv["code"] != "0") {
        err = "키 API 거부 code=" + kv["code"] + " msg=" + kv["msg"];
        return false;
    }
    return true;
}

static bool decodeDek(std::string &b64, std::string &dek, std::string &err) {
    dek = decodeBase64(b64);
    wipe(b64);
    if (dek.size() != kKeyBytes) {
        err = "키 API 의 dek 길이 오류(" + std::to_string(dek.size()) + "바이트, 32 필요)";
        wipe(dek);
        return false;
    }
    return true;
}

bool requestDataKey(const std::string &app, const std::string &stream, const std::string &file_path, KeyMaterial &out, std::string &err) {
    {
        std::lock_guard<std::mutex> lock(s_hook_mutex);
        if (s_data_key_hook) return s_data_key_hook(app, stream, file_path, out, err);
    }
    std::map<std::string, std::string> kv;
    const std::string body = "{\"app\":\"" + jsonEscape(app) + "\",\"stream\":\"" + jsonEscape(stream) + "\",\"file_path\":\"" + jsonEscape(file_path) + "\"}";
    if (!postKeyApi(body, kv, err)) return false;
    out.key_id = kv["key_id"];
    out.wrapped = kv["wrapped"];
    if (out.wrapped.empty()) {
        wipe(kv["dek"]);
        err = "키 API 응답에 wrapped 없음";
        return false;
    }
    return decodeDek(kv["dek"], out.dek, err);
}

bool requestUnwrap(const std::string &wrapped, std::string &dek, std::string &err) {
    {
        std::lock_guard<std::mutex> lock(s_hook_mutex);
        if (s_unwrap_hook) return s_unwrap_hook(wrapped, dek, err);
    }
    std::map<std::string, std::string> kv;
    if (!postKeyApi("{\"unwrap\":\"" + jsonEscape(wrapped) + "\"}", kv, err)) return false;
    return decodeDek(kv["dek"], dek, err);
}

} // namespace recordcrypto
} // namespace mediakit
