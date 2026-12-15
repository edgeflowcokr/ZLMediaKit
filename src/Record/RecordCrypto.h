/*
 * EdgeFlowAI: 공공판(국가용 보안요구사항 V3.0 34장 1.3.1) 녹화 I-프레임 암호화.
 *
 * 계약(정본: docs/RECORDING_ENCRYPTION_DESIGN.md §11 「구현」):
 *  - config.ini [record] encrypt=1 일 때만 동작. 0 이면 녹화 파일·경로가 지금과 바이트 단위로 같다.
 *  - 새 mp4 를 열 때 [record] encryptKeyApi 로 POST {"app","stream","file_path"}
 *      → {"code":0,"key_id":"..","dek":"<base64 32바이트>","wrapped":"<불투명>"}.
 *    실패하면 그 조각은 녹화하지 않는다(평문 저장 금지).
 *  - H.264 IDR(NAL 5)·H.265 IRAP(NAL 16~21) 의 NAL 헤더 뒤 바이트만 AES-256-CTR 제자리 암호화(길이 불변).
 *    암호화 구간(NAL 하나)마다 무작위 16바이트 IV = 첫 카운터 블록(128비트 빅엔디언 전체 증가, OpenSSL·Go cipher.NewCTR 와 같음).
 *  - 사이드카 `<mp4 경로>.efenc`(JSON Lines):
 *      {"v":1,"alg":"aes-256-ctr","key_id":"..","wrapped":".."}
 *      {"o":<파일 내 절대 오프셋>,"l":<길이>,"iv":"<hex32>"} ...
 *      {"end":true,"hmac":"<hex HMAC-SHA256(DEK, mp4 파일 전체)>"}   (조각을 닫을 때)
 *  - 읽기: 사이드카가 있으면 encryptKeyApi 로 POST {"unwrap":"<wrapped>"} → {"code":0,"dek":".."} 로 복호.
 *  키(DEK)는 메모리에서만 쓰고 로그에 찍지 않는다.
 */

#ifndef ZLMEDIAKIT_RECORDCRYPTO_H
#define ZLMEDIAKIT_RECORDCRYPTO_H

#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include "Extension/Frame.h"

namespace mediakit {
namespace recordcrypto {

constexpr size_t kKeyBytes = 32;
constexpr size_t kIvBytes = 16;

// 키를 못 받아 조각을 열지 않았다(평문 저장 금지). 녹화기는 다음 조각에서 다시 시도한다.
class KeyUnavailable : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct Range {
    uint64_t offset = 0; // mp4 파일 내 절대 오프셋
    uint32_t length = 0;
    std::array<uint8_t, kIvBytes> iv {};
};

struct KeyMaterial {
    std::string key_id;
    std::string dek; // 원시 32바이트 — 로그 금지
    std::string wrapped;
    ~KeyMaterial();
};

// 메모리의 비밀 값을 지운다(OpenSSL 이 있으면 OPENSSL_cleanse).
void wipe(std::string &secret);

// 이 빌드에서 암호화를 쓸 수 있는가(OpenSSL 없이 빌드되면 false → encrypt=1 이면 녹화 거부).
bool available();

// NAL 첫 바이트(H.265 는 2바이트 헤더의 첫 바이트)가 암호화 대상(IDR·IRAP)인가.
bool isIrapNal(CodecId codec, uint8_t nal_first_byte);
// NAL 헤더 길이(H.264 1, H.265 2, 그 외 0).
size_t nalHeaderSize(CodecId codec);

// AES-256-CTR. stream_offset 은 IV(첫 카운터) 기준 바이트 위치 — 구간 중간부터도 복호할 수 있다. 암·복호 같은 연산.
bool aesCtr(const std::string &key, const uint8_t *iv, uint64_t stream_offset, uint8_t *data, size_t size);

// mp4 길이 접두(4바이트) NAL 묶음 샘플에서 IDR/IRAP 페이로드를 제자리 암호화하고 구간을 out 에 덧붙인다.
// base_offset = data[0] 의 파일 오프셋. 형식 오류·암호 실패면 false(호출자는 샘플을 버린다 — 평문 IDR 저장 금지).
bool encryptSample(CodecId codec, const std::string &key, uint8_t *data, size_t size, uint64_t base_offset,
                   std::vector<Range> &out, std::string &err);

// HMAC-SHA256(key, 파일 전체) 소문자 hex.
bool hmacSha256File(const std::string &key, const std::string &path, std::string &hex_out, std::string &err);
std::string hmacSha256Hex(const std::string &key, const std::string &data);
std::string sha256Hex(const std::string &data);

std::string toHex(const uint8_t *data, size_t size);
bool fromHex(const std::string &hex, std::string &out);

// ---- 사이드카 ----
std::string sidecarPath(const std::string &mp4_path);

class SidecarWriter {
public:
    ~SidecarWriter();
    bool open(const std::string &path, const std::string &key_id, const std::string &wrapped, std::string &err);
    bool append(const std::vector<Range> &ranges, std::string &err);
    bool finish(const std::string &hmac_hex, std::string &err);
    void close();
    const std::string &path() const { return _path; }

private:
    bool writeLine(const std::string &line, std::string &err);
    std::string _path;
    FILE *_fp = nullptr;
};

struct Sidecar {
    std::string key_id;
    std::string wrapped;
    std::map<uint64_t, Range> ranges; // offset → 구간
    bool ended = false;
    std::string hmac;
};

bool readSidecar(const std::string &path, Sidecar &out, std::string &err);

// [offset, offset+size) 와 겹치는 구간을 제자리 복호한다(구간 일부만 걸쳐도 CTR 위치를 맞춘다).
bool decryptBuffer(const std::string &key, const Sidecar &sidecar, uint64_t offset, uint8_t *data, size_t size);

// ---- 키 API ----
// encryptKeyApi 로 새 DEK 를 받는다. 실패 사유는 err(키 값 미포함).
bool requestDataKey(const std::string &app, const std::string &stream, const std::string &file_path,
                    KeyMaterial &out, std::string &err);
// encryptKeyApi 로 wrapped 를 풀어 DEK 를 받는다.
bool requestUnwrap(const std::string &wrapped, std::string &dek, std::string &err);

// 시험 전용: 키 API 대체(빈 함수면 HTTP 기본 경로로 되돌림).
using DataKeyHook = std::function<bool(const std::string &app, const std::string &stream, const std::string &file_path,
                                       KeyMaterial &out, std::string &err)>;
using UnwrapHook = std::function<bool(const std::string &wrapped, std::string &dek, std::string &err)>;
void setKeyHooksForTest(DataKeyHook data_key, UnwrapHook unwrap);

// ---- 내부 유틸(시험 대상) ----
// 평평한 JSON 객체의 최상위 키 → 값(문자열은 이스케이프 해제, 숫자·불리언은 원문, 중첩 값은 건너뜀).
bool parseFlatJson(const std::string &text, std::map<std::string, std::string> &out);
std::string jsonEscape(const std::string &value);

// http://host:port/path?query 로 JSON 본문 POST(블로킹, 127.0.0.1 키 API 용 — TLS 없음). status 2xx 만 성공.
bool httpPostJson(const std::string &url, const std::string &body, std::string &response, std::string &err,
                  int timeout_ms = 3000);

} // namespace recordcrypto
} // namespace mediakit

#endif // ZLMEDIAKIT_RECORDCRYPTO_H
