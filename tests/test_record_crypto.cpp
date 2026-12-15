// EdgeFlowAI 공공판 녹화 I-프레임 암호화 시험(Record/RecordCrypto.h 계약).
// 암호화 왕복·IDR/IRAP 판별·사이드카 오프셋·encrypt=0 불변(mdat 동일)·키 실패 시 파일 미생성·복호 재송출을 본다.
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#if defined(ENABLE_MP4) && defined(ENABLE_OPENSSL)
#include "Common/config.h"
#include "Record/MP4Demuxer.h"
#include "Record/MP4Muxer.h"
#include "Record/RecordCrypto.h"
#include "ext-codec/H264.h"
#include "Util/File.h"
#include "Util/base64.h"
#include "Util/util.h"
#if defined(_WIN32)
#include <windows.h>
#endif

using namespace mediakit;
using namespace mediakit::recordcrypto;
using namespace toolkit;

static int failures = 0;
static void check(bool ok, const char *name) {
    std::cout << name << " result=" << (ok ? "PASS" : "FAIL") << '\n';
    failures += !ok;
}

static std::string unhex(const std::string &hex) {
    std::string out;
    fromHex(hex, out);
    return out;
}

static std::string readAll(const std::string &path) {
    std::string out;
    FILE *fp = fopen(path.data(), "rb");
    if (!fp) return out;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) out.append(buf, n);
    fclose(fp);
    return out;
}

static std::string tempBase() {
#if defined(_WIN32)
    char folder[MAX_PATH + 1] = {};
    GetTempPathA(sizeof(folder), folder);
    return std::string(folder) + "efenc_test_" + makeRandStr(8);
#else
    return "/tmp/efenc_test_" + makeRandStr(8);
#endif
}

static void setConfig(const std::string &key, const std::string &value) {
    mINI::Instance()[key] = value;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

static void testPrimitives() {
    // IDR/IRAP 판별
    check(isIrapNal(CodecH264, 0x65) && isIrapNal(CodecH264, 0x25), "h264_idr_nal5_is_irap");
    check(!isIrapNal(CodecH264, 0x41) && !isIrapNal(CodecH264, 0x67) && !isIrapNal(CodecH264, 0x68) && !isIrapNal(CodecH264, 0x06),
          "h264_p_sps_pps_sei_not_irap");
    check(isIrapNal(CodecH265, 16 << 1) && isIrapNal(CodecH265, 19 << 1) && isIrapNal(CodecH265, 21 << 1), "h265_nal16_19_21_is_irap");
    check(!isIrapNal(CodecH265, 1 << 1) && !isIrapNal(CodecH265, 15 << 1) && !isIrapNal(CodecH265, 22 << 1)
              && !isIrapNal(CodecH265, 32 << 1) && !isIrapNal(CodecH265, 33 << 1) && !isIrapNal(CodecH265, 34 << 1) && !isIrapNal(CodecH265, 39 << 1),
          "h265_trail_rsv_vps_sps_pps_sei_not_irap");
    check(!isIrapNal(CodecAAC, 0x65), "audio_never_irap");

    // NIST SP 800-38A F.5.5 CTR-AES256
    const std::string key = unhex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
    const std::string iv = unhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    std::string block = unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    check(aesCtr(key, (const uint8_t *)iv.data(), 0, (uint8_t *)&block[0], block.size())
              && toHex((const uint8_t *)block.data(), block.size()) == "601ec313775789a5b7a7f504bbf3d228f443e3ca4d62b59aca84e990cacaf5c5",
          "aes256_ctr_nist_vector");

    // 임의 위치 복호(CTR 위치 맞춤)·128비트 카운터 넘김
    std::string plain(1000, '\0');
    for (size_t i = 0; i < plain.size(); ++i) plain[i] = char(i * 7 + 3);
    std::string enc = plain;
    aesCtr(key, (const uint8_t *)iv.data(), 0, (uint8_t *)&enc[0], enc.size());
    std::string tail = enc.substr(37);
    aesCtr(key, (const uint8_t *)iv.data(), 37, (uint8_t *)&tail[0], tail.size());
    check(tail == plain.substr(37), "aes_ctr_decrypt_from_mid_offset");
    const std::string ones(16, '\xff'), zeros(16, '\0');
    std::string a(32, 'x'), b(32, 'x');
    aesCtr(key, (const uint8_t *)ones.data(), 16, (uint8_t *)&a[0], a.size());
    aesCtr(key, (const uint8_t *)zeros.data(), 0, (uint8_t *)&b[0], b.size());
    check(a == b, "aes_ctr_counter_wraps_128bit_big_endian");

    // RFC 4231 test case 2
    check(hmacSha256Hex("Jefe", "what do ya want for nothing?") == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
          "hmac_sha256_rfc4231");

    // JSON
    std::map<std::string, std::string> kv;
    check(parseFlatJson("{\"code\":0,\"key_id\":\"k\\\"1\",\"dek\":\"QUJD\",\"nested\":{\"a\":[1,\"}\"]},\"ok\":true}", kv)
              && kv["code"] == "0" && kv["key_id"] == "k\"1" && kv["dek"] == "QUJD" && kv["ok"] == "true" && !kv.count("nested"),
          "flat_json_parse_with_nested_skip");
    kv.clear();
    check(!parseFlatJson("{\"a\":", kv), "flat_json_rejects_truncated");

    // 샘플 암호화: SPS/PPS/SEI 평문, IDR 은 NAL 헤더 뒤만
    std::string nal_sps("\x67\x4d\x00\x33", 4), nal_pps("\x68\xee\x3c\x80", 4), nal_sei("\x06\x05\x01\x02", 4);
    std::string nal_idr = "\x65";
    for (int i = 0; i < 300; ++i) nal_idr += char(i);
    std::string sample;
    for (const std::string *n : {&nal_sps, &nal_pps, &nal_sei, &nal_idr}) {
        const uint32_t len = (uint32_t)n->size();
        const char be[4] = {char(len >> 24), char(len >> 16), char(len >> 8), char(len)};
        sample.append(be, 4);
        sample += *n;
    }
    std::string cipher = sample;
    std::vector<Range> ranges;
    std::string err;
    const uint64_t base = 4096;
    const bool ok = encryptSample(CodecH264, std::string(32, 'K'), (uint8_t *)&cipher[0], cipher.size(), base, ranges, err);
    const size_t idr_pos = sample.size() - nal_idr.size();
    check(ok && ranges.size() == 1 && ranges[0].offset == base + idr_pos + 1 && ranges[0].length == nal_idr.size() - 1,
          "sample_encrypt_range_offset_is_after_nal_header");
    check(cipher.size() == sample.size() && cipher.compare(0, idr_pos + 1, sample, 0, idr_pos + 1) == 0
              && cipher.compare(idr_pos + 1, std::string::npos, sample, idr_pos + 1, std::string::npos) != 0,
          "sample_encrypt_length_invariant_only_idr_payload_changed");
    Sidecar sc;
    for (auto &r : ranges) sc.ranges[r.offset] = r;
    std::string restore = cipher.substr(10); // 샘플 일부(구간 앞쪽 바깥에서 시작)만 복호해도 맞아야 한다
    check(decryptBuffer(std::string(32, 'K'), sc, base + 10, (uint8_t *)&restore[0], restore.size()) && restore == sample.substr(10),
          "decrypt_buffer_restores_partial_window");
    std::string bad = sample;
    bad[3] = (char)0x7f; // NAL 길이 초과
    ranges.clear();
    check(!encryptSample(CodecH264, std::string(32, 'K'), (uint8_t *)&bad[0], bad.size(), 0, ranges, err), "malformed_sample_rejected");
}

static Frame::Ptr h264(const std::string &nal, uint64_t stamp) {
    auto f = FrameImp::create<H264Frame>();
    f->_prefix_size = 4;
    f->_buffer.assign("\0\0\0\1", 4);
    f->_buffer.append(nal);
    f->_dts = f->_pts = stamp;
    return f;
}

static Track::Ptr video() {
    auto t = std::make_shared<H264Track>(decodeBase64("Z00AM4qKUDwBE/Kg"), decodeBase64("aO48gA=="), 0, 0);
    t->setIndex(0);
    return t;
}

static std::vector<std::string> frames() {
    std::vector<std::string> out;
    for (int g = 0; g < 3; ++g) {
        // NAL 헤더 다음 바이트 0x80 = first_mb_in_slice 0(새 픽처 시작) — 병합기가 픽처 경계로 본다.
        std::string idr = "\x65\x80";
        for (int i = 0; i < 3000; ++i) idr += char((i * 31 + g * 7) & 0xff);
        out.push_back(idr);
        for (int p = 0; p < 4; ++p) {
            std::string pf = "\x41\x80";
            for (int i = 0; i < 500; ++i) pf += char((i + p + g) & 0xff);
            out.push_back(pf);
        }
    }
    return out;
}

static void writeFile(const std::string &path) {
    MP4Muxer muxer;
    muxer.openMP4(path, "live", "cam1", path);
    muxer.addTrack(video());
    uint64_t stamp = 0;
    for (auto &nal : frames()) {
        muxer.inputFrame(h264(nal, stamp));
        stamp += 40;
    }
    muxer.flush();
    muxer.closeMP4();
}

static std::string mdatPayload(const std::string &file) {
    const auto pos = file.find("mdat");
    if (pos == std::string::npos || pos < 4) return "";
    const uint32_t size = (uint8_t(file[pos - 4]) << 24) | (uint8_t(file[pos - 3]) << 16) | (uint8_t(file[pos - 2]) << 8) | uint8_t(file[pos - 1]);
    return file.substr(pos + 4, size - 8);
}

static void testRecording() {
    const std::string kDek(32, '\x5a');
    int data_key_calls = 0;
    setKeyHooksForTest(
        [&](const std::string &app, const std::string &stream, const std::string &file_path, KeyMaterial &out, std::string &err) {
            ++data_key_calls;
            out.key_id = "kid-1";
            out.wrapped = "wrapped:" + app + "/" + stream;
            out.dek = kDek;
            return true;
        },
        [&](const std::string &wrapped, std::string &dek, std::string &err) {
            if (wrapped != "wrapped:live/cam1") { err = "unknown"; return false; }
            dek = kDek;
            return true;
        });

    const auto base = tempBase();
    const auto plain_path = base + "_plain.mp4", enc_path = base + "_enc.mp4";

    setConfig(Record::kEncrypt, "0");
    writeFile(plain_path);
    check(!File::fileExist(sidecarPath(plain_path)) && data_key_calls == 0, "encrypt0_no_sidecar_no_key_request");

    setConfig(Record::kEncrypt, "1");
    writeFile(enc_path);
    check(data_key_calls == 1, "encrypt1_requests_key_once_per_file");

    const auto plain = readAll(plain_path), enc = readAll(enc_path);
    Sidecar sc;
    std::string err;
    const bool read_ok = readSidecar(sidecarPath(enc_path), sc, err);
    check(read_ok && sc.key_id == "kid-1" && sc.wrapped == "wrapped:live/cam1" && sc.ranges.size() == 3 && sc.ended,
          "sidecar_header_three_idr_ranges_and_end_line");
    check(plain.size() == enc.size(), "encrypted_file_length_invariant");

    // 사이드카 오프셋이 실제 mdat 안 IDR 페이로드를 가리키는가: 원본 IDR 바이트가 평문 파일의 같은 오프셋에 있다.
    const auto originals = frames();
    bool offsets_ok = read_ok && !sc.ranges.empty();
    size_t idx = 0;
    for (auto &pr : sc.ranges) {
        const auto &r = pr.second;
        const auto &idr = originals[idx * 5];
        offsets_ok = offsets_ok && r.length == idr.size() - 1 && r.offset + r.length <= plain.size()
            && plain.compare((size_t)r.offset, r.length, idr, 1, std::string::npos) == 0
            && enc.compare((size_t)r.offset, r.length, idr, 1, std::string::npos) != 0;
        ++idx;
    }
    check(offsets_ok, "sidecar_offsets_point_at_idr_payload_in_mdat");

    // 구간을 복호하면 mdat 가 평문 녹화(encrypt=0)와 바이트 단위로 같다 = 구간 밖은 평문 그대로.
    std::string dec = enc;
    decryptBuffer(kDek, sc, 0, (uint8_t *)&dec[0], dec.size());
    check(!mdatPayload(plain).empty() && mdatPayload(dec) == mdatPayload(plain), "decrypted_mdat_equals_plain_recording");

    std::string hmac;
    check(hmacSha256File(kDek, enc_path, hmac, err) && hmac == sc.hmac, "sidecar_hmac_matches_file");

    // 재송출(MP4Demuxer) 복호: 읽은 IDR 이 원본과 같다.
    {
        MP4Demuxer demuxer;
        demuxer.openMP4(enc_path);
        bool key = false, eof = false;
        int idr_seen = 0, idr_match = 0;
        for (int guard = 0; guard < 100 && !eof; ++guard) {
            auto f = demuxer.readFrame(key, eof);
            if (!f) continue;
            std::string data(f->data(), f->size());
            for (int g = 0; g < 3; ++g) {
                if (data.find(originals[g * 5]) != std::string::npos) ++idr_match;
            }
            if (key) ++idr_seen;
        }
        check(idr_seen == 3 && idr_match == 3, "demuxer_decrypts_idr_on_replay");
    }

    // 키 실패: 파일·사이드카를 만들지 않고 KeyUnavailable
    setKeyHooksForTest(
        [](const std::string &, const std::string &, const std::string &, KeyMaterial &, std::string &err) { err = "down"; return false; }, nullptr);
    const auto fail_path = base + "_fail.mp4";
    bool threw = false;
    try {
        MP4Muxer muxer;
        muxer.openMP4(fail_path, "live", "cam1", fail_path);
    } catch (KeyUnavailable &) {
        threw = true;
    }
    check(threw && !File::fileExist(fail_path) && !File::fileExist(sidecarPath(fail_path)), "key_failure_creates_no_plaintext_file");

    setKeyHooksForTest(nullptr, nullptr);
    setConfig(Record::kEncrypt, "0");
    for (auto &p : {plain_path, enc_path}) {
        File::delete_file(p, false, false);
        File::delete_file(sidecarPath(p), false, false);
    }
}

int main() {
    testPrimitives();
    testRecording();
    std::cout << (failures ? "FAILED " : "ALL PASS ") << failures << '\n';
    return failures ? 1 : 0;
}
#else
int main() {
    std::cout << "SKIP: ENABLE_MP4·ENABLE_OPENSSL 필요\n";
    return 0;
}
#endif
