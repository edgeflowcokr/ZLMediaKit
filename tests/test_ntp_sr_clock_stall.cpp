// 라이브 RTSP 의 첫 SR·이상 SR 이 프레임 시각을 멈추게 하던 결함의 재현·회귀 시험.
//
// 2026-12-07 .5 HITRON 카메라(H.264 30fps, B프레임 없음): 카메라 NTP 시계가 실제보다 228일 뒤였다.
// SR 이 오기 전 프레임은 로컬 시계(잠정 기준)로 시각을 받고, 첫 SR(약 5~7초 뒤)이 오면 NtpStamp 가 시계를 카메라 NTP 로
// 다시 잡아 시각이 228일 뒤로 튀었다. 하류 H264RtpDecoder 의 DtsGenerator 는 이 역행을 B프레임으로 오인해 판정을 재시작하고,
// PTS 가 직전 최대값을 넘을 때까지(=영원히) dts 를 같은 값으로 붙잡았다 → 녹화 1k fps·이벤트 클립 시간축 눌림.
// 미디어 로그: `B프레임 감지 — DTS 판정 재시작 ... pts=1776876188056, 이전 최대 pts=1796611604888`.
//
// 이 시험은 RtpTrack(NtpStamp) → DtsGenerator 경로를 실제 코드로 흉내 낸다(H264RtpDecoder::outputFrame 과 같은 호출).
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>
#include "Common/Stamp.h"
#include "Rtsp/RtpReceiver.h"
#include "Util/util.h"

using namespace mediakit;

static int failures = 0;

static void expect(bool ok, const char *name) {
    std::cout << name << " result=" << (ok ? "PASS" : "FAIL") << '\n';
    failures += !ok;
}

namespace {

constexpr uint32_t kRate = 90000;
constexpr uint32_t kTick = 3000; // 30fps
constexpr int64_t kDays228Ms = int64_t(228) * 24 * 3600 * 1000;

// RtpTrack → (H264RtpDecoder 처럼) DtsGenerator 로 프레임 dts 를 만든다.
struct Pipeline {
    RtpTrackImp track;
    DtsGenerator dts_gen;
    std::vector<uint64_t> pts; // NtpStamp 가 낸 프레임 시각(ms)
    std::vector<uint64_t> dts; // DtsGenerator 가 낸 dts(ms)
    uint16_t seq = 1;

    Pipeline() {
        track.setOnSorted([this](RtpPacket::Ptr packet) {
            uint64_t out = 0;
            dts_gen.getDts(packet->ntp_stamp, out);
            pts.push_back(packet->ntp_stamp);
            dts.push_back(out);
        });
    }

    void frame(uint32_t stamp, uint32_t ssrc = 1) {
        std::array<uint8_t, 14> bytes {{0x80, 0xE0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x65, 0x80}};
        const auto wire_seq = htons(seq++);
        const auto wire_stamp = htonl(stamp);
        const auto wire_ssrc = htonl(ssrc);
        memcpy(bytes.data() + 2, &wire_seq, 2);
        memcpy(bytes.data() + 4, &wire_stamp, 4);
        memcpy(bytes.data() + 8, &wire_ssrc, 4);
        track.inputRtp(TrackVideo, kRate, bytes.data(), bytes.size());
    }
};

struct Span {
    int64_t advance_ms = 0; // 구간 끝 dts - 구간 시작 dts
    size_t longest_hold = 0; // dts 가 같은 값으로 연속한 최대 프레임 수
    bool monotonic = true; // pts·dts 가 뒤로 가지 않음
    uint64_t max_pts_step = 0; // 연속 프레임 pts 차 최대(ms)
};

Span measure(const Pipeline &p, size_t from) {
    Span s;
    if (p.dts.size() <= from + 1) {
        return s;
    }
    s.advance_ms = int64_t(p.dts.back()) - int64_t(p.dts[from]);
    size_t hold = 1;
    for (size_t i = from + 1; i < p.dts.size(); ++i) {
        if (p.dts[i] < p.dts[i - 1] || p.pts[i] < p.pts[i - 1]) {
            s.monotonic = false;
        }
        if (p.pts[i] >= p.pts[i - 1]) {
            s.max_pts_step = (std::max)(s.max_pts_step, p.pts[i] - p.pts[i - 1]);
        }
        hold = p.dts[i] == p.dts[i - 1] ? hold + 1 : 1;
        s.longest_hold = (std::max)(s.longest_hold, hold);
    }
    return s;
}

void print(const char *name, const Span &s) {
    std::cout << name << " advance_ms=" << s.advance_ms << " longest_hold=" << s.longest_hold << " monotonic=" << s.monotonic
              << " max_pts_step=" << s.max_pts_step << '\n';
}

} // namespace

int main() {
    // 1) .5 HITRON 재현: SR 전 6초를 로컬 시계로 보낸 뒤, 228일 뒤처진 카메라 NTP 로 첫 SR 이 온다. 이후 10초.
    {
        Pipeline p;
        uint32_t rtp = 1000000;
        for (int i = 0; i < 180; ++i, rtp += kTick) p.frame(rtp);
        const auto first_sr_index = p.dts.size();
        const auto camera_ntp = toolkit::getCurrentMillisecond(true) - kDays228Ms;
        p.track.setNtpStamp(rtp, camera_ntp, true);
        // 이후 카메라는 자기 시계로 일관된 SR 을 5초마다 보낸다 — 흡수한 영역 차를 그대로 써서 시계가 흔들리지 않아야 한다.
        for (int i = 0; i < 300; ++i, rtp += kTick) {
            if (i && i % 150 == 0) p.track.setNtpStamp(rtp, camera_ntp + uint64_t(i) * kTick / 90, true);
            p.frame(rtp);
        }
        const auto s = measure(p, first_sr_index - 1);
        print("camera_clock_228_days_behind", s);
        expect(s.advance_ms >= 9999 && s.advance_ms <= 10001 && s.longest_hold <= 1 && s.monotonic && s.max_pts_step <= 34,
               "first_sr_far_behind_keeps_frame_clock_running");
    }
    // 2) 카메라 시계가 며칠 앞선 경우: 첫 SR 로 시각이 앞으로 튀지 않는다.
    {
        Pipeline p;
        uint32_t rtp = 5000;
        for (int i = 0; i < 180; ++i, rtp += kTick) p.frame(rtp);
        const auto first_sr_index = p.dts.size();
        p.track.setNtpStamp(rtp, toolkit::getCurrentMillisecond(true) + 3 * 24 * 3600 * 1000LL, true);
        for (int i = 0; i < 300; ++i, rtp += kTick) p.frame(rtp);
        const auto s = measure(p, first_sr_index - 1);
        print("camera_clock_3_days_ahead", s);
        expect(s.advance_ms >= 9900 && s.advance_ms <= 10100 && s.longest_hold <= 1 && s.monotonic && s.max_pts_step <= 34,
               "first_sr_far_ahead_does_not_jump");
    }
    // 3) 실시간으로 흐른 잠정 시계 + 434ms 뒤처진 첫 SR(.5 로그의 위상 차): 되감지 않고 천천히 맞춘다.
    {
        Pipeline p;
        uint32_t rtp = 700000;
        p.frame(rtp);
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        for (int i = 0; i < 30; ++i) {
            rtp += kTick;
            p.frame(rtp);
        }
        const auto first_sr_index = p.dts.size();
        p.track.setNtpStamp(rtp, toolkit::getCurrentMillisecond(true) - 434, true);
        for (int i = 0; i < 300; ++i) {
            rtp += kTick;
            p.frame(rtp);
        }
        const auto s = measure(p, first_sr_index - 1);
        print("first_sr_434ms_behind_realtime", s);
        // 300프레임 × 프레임당 최대 33µs 음의 기울이기 ≈ -10ms(보정이 실제로 일어나는지까지 본다).
        expect(s.advance_ms >= 9986 && s.advance_ms <= 9994 && s.longest_hold <= 1 && s.monotonic && s.max_pts_step <= 34,
               "small_first_sr_phase_is_slewed_not_rewound");
    }
    // 4) 연속 앵커가 선 뒤 카메라 시계가 며칠 뒤로 재설정돼도(RTP 는 그대로 진행) 프레임 시각은 RTP 를 따른다.
    {
        Pipeline p;
        uint32_t rtp = 90000;
        const uint64_t base = 1700000000000ULL;
        p.track.setNtpStamp(rtp, base, true);
        for (int i = 0; i < 300; ++i, rtp += kTick) p.frame(rtp);
        p.track.setNtpStamp(rtp, base + 10000 - 5 * 24 * 3600 * 1000ULL, true);
        for (int i = 0; i < 150; ++i, rtp += kTick) p.frame(rtp);
        p.track.setNtpStamp(rtp, base + 15000 - 5 * 24 * 3600 * 1000ULL, true);
        for (int i = 0; i < 150; ++i, rtp += kTick) p.frame(rtp);
        const auto s = measure(p, 0);
        print("camera_clock_reset_backward", s);
        expect(s.advance_ms >= 19900 && s.advance_ms <= 20000 && s.longest_hold <= 1 && s.monotonic && s.max_pts_step <= 34,
               "established_clock_survives_backward_camera_clock_step");
    }
    // 4-2) SR NTP 가 멈춘 출처(.5 다른 카메라: 재접속마다 첫 SR NTP 가 같은 값): 2초마다 같은 NTP 의 SR 이 와도
    //      그 SR 은 쓰지 않고 RTP 진행을 그대로 따른다(기울여 쫓다가 0.1% 느리게 흐르지 않음).
    {
        Pipeline p;
        uint32_t rtp = 90000;
        const uint64_t base = 1700000000000ULL;
        p.track.setNtpStamp(rtp, base, true);
        for (int i = 0; i < 3000; ++i, rtp += kTick) {
            if (i && i % 60 == 0) p.track.setNtpStamp(rtp, base, true);
            p.frame(rtp);
        }
        const auto s = measure(p, 0);
        print("camera_sr_ntp_frozen", s);
        // 2999 프레임 × 3000틱 = 99,966.7ms
        expect(s.advance_ms >= 99960 && s.advance_ms <= 99970 && s.longest_hold <= 1 && s.monotonic && s.max_pts_step <= 34,
               "frozen_sr_ntp_is_ignored_and_rtp_progress_followed");
    }
    // 5) 연속 앵커 뒤 카메라 시계가 며칠 앞으로 재설정: 0.1% 기울이기로 영원히 쫓지 않고 RTP 진행을 그대로 따른다.
    {
        Pipeline p;
        uint32_t rtp = 90000;
        const uint64_t base = 1700000000000ULL;
        p.track.setNtpStamp(rtp, base, true);
        for (int i = 0; i < 150; ++i, rtp += kTick) p.frame(rtp);
        p.track.setNtpStamp(rtp, base + 5000 + 2 * 24 * 3600 * 1000ULL, true);
        for (int i = 0; i < 3000; ++i, rtp += kTick) p.frame(rtp);
        const auto s = measure(p, 0);
        print("camera_clock_reset_forward", s);
        // 3149 프레임 × 3000틱 = 104,966.7ms. 예전 동작(차를 0.1% 로 기울여 쫓음)은 100초 동안 약 +100ms 가 더 붙는다.
        expect(s.advance_ms >= 104960 && s.advance_ms <= 104975 && s.longest_hold <= 1 && s.monotonic && s.max_pts_step <= 34,
               "established_clock_absorbs_forward_camera_clock_step");
    }
    // 6) DtsGenerator 방어: 어디서 왔든 3초 넘는 PTS 역행은 B프레임이 아니라 시간축 불연속이다 — dts 를 붙잡지 않는다.
    {
        DtsGenerator gen;
        uint64_t pts = 1796611604888ULL, dts = 0, prev = 0;
        size_t hold = 1, longest = 1;
        bool monotonic_after_jump = true;
        for (int i = 0; i < 180; ++i, pts += 33) gen.getDts(pts, dts);
        pts -= 20000; // 20초 역행
        for (int i = 0; i < 300; ++i, pts += 33) {
            gen.getDts(pts, dts);
            if (i) {
                hold = dts == prev ? hold + 1 : 1;
                longest = (std::max)(longest, hold);
                monotonic_after_jump = monotonic_after_jump && dts > prev && dts <= pts;
            }
            prev = dts;
        }
        std::cout << "dts_generator_backward_jump longest_hold=" << longest << " last_dts=" << dts << " last_pts=" << pts - 33 << '\n';
        expect(longest <= 1 && monotonic_after_jump && dts == pts - 33, "dts_generator_large_backward_jump_is_discontinuity");
    }
    // 6-2) B프레임 판정이 끝난 스트림(I P B B …)에서 5초 역행: 판정 기준(_last_max_pts)이 멈춰 있어도 불연속으로 잡는다.
    {
        DtsGenerator gen;
        // 디코드 순서 PTS(프레임 단위): 0, 3, 1, 2, 6, 4, 5, 9, 7, 8 …
        auto decode_pts = [](int n) -> int64_t {
            if (n == 0) return 0;
            const int group = (n - 1) / 3, pos = (n - 1) % 3;
            return pos == 0 ? (group + 1) * 3 : group * 3 + pos;
        };
        const uint64_t base = 1796611604888ULL;
        uint64_t dts = 0;
        for (int n = 0; n < 600; ++n) gen.getDts(base + uint64_t(decode_pts(n) * 33), dts);
        const uint64_t jumped = base + 600 * 33 - 5000;
        std::vector<uint64_t> out_pts, out_dts;
        for (int n = 0; n < 300; ++n) {
            const auto pts = jumped + uint64_t(decode_pts(n) * 33);
            gen.getDts(pts, dts);
            out_pts.push_back(pts);
            out_dts.push_back(dts);
        }
        bool ok = true;
        for (size_t i = 10; i < out_dts.size(); ++i) {
            ok = ok && out_dts[i] >= out_dts[i - 1] && out_dts[i] <= out_pts[i];
        }
        const auto progress = int64_t(out_dts.back()) - int64_t(out_dts[10]);
        std::cout << "dts_generator_bframe_backward_jump progress_ms=" << progress << " first_dts=" << out_dts[0]
                  << " jumped_pts=" << jumped << '\n';
        expect(ok && progress >= 289 * 33 - 100 && out_dts[0] <= jumped + 200, "dts_generator_bframe_stream_backward_jump_is_discontinuity");
    }
    // 6-3) 같은 출처의 음성·영상에서 첫 SR 이 엇갈려 올 때(영상은 첫 패킷 전, 음성은 첫 패킷 뒤 — 또는 그 반대)
    //      두 트랙이 서로 다른 시계 영역(카메라 NTP vs 이 서버 시계)에 고정되지 않는다.
    {
        struct AvReceiver : public RtpReceiver {
            uint64_t last[2] = {0, 0};
            void onRtpSorted(RtpPacket::Ptr rtp, int index) override { last[index] = rtp->ntp_stamp; }
            void send(int index, uint32_t stamp, uint16_t seq) {
                std::array<uint8_t, 14> bytes {{0x80, uint8_t(index == 0 ? 0xE0 : 0x00), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x65, 0x80}};
                const auto wire_seq = htons(seq);
                const auto wire_stamp = htonl(stamp);
                const auto wire_ssrc = htonl(uint32_t(100 + index));
                memcpy(bytes.data() + 2, &wire_seq, 2);
                memcpy(bytes.data() + 4, &wire_stamp, 4);
                memcpy(bytes.data() + 8, &wire_ssrc, 4);
                handleOneRtp(index, index == 0 ? TrackVideo : TrackAudio, index == 0 ? 90000 : 8000, bytes.data(), bytes.size());
            }
            void setSr(int index, uint32_t rtp, uint64_t ntp) { setNtpStamp(index, rtp, ntp, true); }
        };
        for (int order = 0; order < 2; ++order) {
            AvReceiver r;
            const uint64_t camera_t0 = toolkit::getCurrentMillisecond(true) - kDays228Ms;
            const uint32_t v0 = 1000000, a0 = 50000;
            if (order == 0) {
                r.setSr(0, v0, camera_t0); // 영상: SR 먼저(카메라 NTP 로 정확한 기준)
                r.send(0, v0, 1);
                r.send(1, a0, 1); // 음성: 패킷 먼저(잠정 시계)
            } else {
                r.send(1, a0, 1); // 음성: 패킷 먼저(잠정 시계 = 이 서버 시계)
                r.setSr(0, v0, camera_t0); // 영상: 그 뒤 SR 이 첫 패킷보다 먼저
                r.send(0, v0, 1);
            }
            uint16_t vseq = 2, aseq = 2;
            for (int i = 1; i <= 30; ++i) r.send(0, v0 + i * 3000, vseq++);
            for (int i = 1; i <= 50; ++i) r.send(1, a0 + i * 160, aseq++);
            r.setSr(1, a0 + 50 * 160, camera_t0 + 1000); // 음성 첫 SR(첫 패킷 뒤): 카메라 시계로 1초 지점
            for (int i = 31; i <= 60; ++i) r.send(0, v0 + i * 3000, vseq++); // 영상 2초 지점까지
            for (int i = 51; i <= 100; ++i) r.send(1, a0 + i * 160, aseq++); // 음성 2초 지점까지
            const auto av_gap = int64_t(r.last[0]) - int64_t(r.last[1]);
            std::cout << "av_first_sr_order=" << order << " video_ms=" << r.last[0] << " audio_ms=" << r.last[1] << " gap_ms=" << av_gap << '\n';
            expect(av_gap >= -50 && av_gap <= 50, order == 0 ? "av_share_clock_domain_video_sr_first" : "av_share_clock_domain_audio_packet_first");
        }
    }
    // 7) 정상 카메라(첫 SR 이 첫 패킷보다 먼저 옴)·RTP 직접 보존은 그대로: 첫 SR 이 정확한 기준이 된다.
    {
        Pipeline p;
        p.track.setNtpStamp(90000, 100000, true);
        p.frame(90000);
        p.frame(92970);
        expect(p.pts.size() == 2 && p.pts[0] == 100000 && p.pts[1] == 100033, "sr_before_first_packet_keeps_exact_anchor");
        Pipeline d;
        d.track.setDirectStamp(true);
        d.frame(90000);
        d.track.setNtpStamp(90000, 100000, true);
        d.frame(93000);
        expect(d.pts.size() == 2 && d.pts[0] == 1000 && d.pts[1] == 1033, "direct_stamp_ignores_sender_reports");
    }
    std::cout << "failures=" << failures << '\n';
    return failures ? 1 : 0;
}
