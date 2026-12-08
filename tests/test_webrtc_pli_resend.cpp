// WHEP 재생 세션의 키프레임 요청(PLI/FIR) 응답 — GOP 캐시 재전송의 seq·timestamp 연속성과 응답 간격 제한 시험.
//
// 2026-12 withsys: 카메라↔서버 구간 흔들림(ping 22~70ms)으로 원본에 0.6~1.1초 공백이 생기면 브라우저 WebRTC 가 늦은 프레임을
// 버리고 멈췄다(45초에 멈춤 10·버림 96). 미디어 서버가 브라우저 PLI 를 무시해 다음 자연 IDR 까지 화면이 멈췄으므로,
// PLI 를 받으면 그 시청자에게만 마지막 IDR 부터 GOP 캐시를 다시 보낸다. 이때 브라우저가 재전송 프레임을 중복·과거 프레임으로
// 버리지 않도록 seq 는 이어 가고 timestamp 는 마지막 송출 바로 뒤로 붙인다(WebRtcPlayerContinuity.h).
//
// 이 시험은 WebRtcPlayer 가 쓰는 같은 코드(RtpContinuity·KeyFrameRequestGate)와 ZLToolKit 링 독자의 flushGop 을 직접 부른다.
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <vector>
#include "Util/RingBuffer.h"
#include "Util/List.h"
#include "../webrtc/WebRtcPlayerContinuity.h"

using namespace mediakit;
using namespace toolkit;

static int failures = 0;

static void expect(bool ok, const char *name) {
    std::cout << name << " result=" << (ok ? "PASS" : "FAIL") << '\n';
    failures += !ok;
}

namespace {

constexpr uint32_t kTick = 3000; // 90 kHz·30 fps

RtpPacket::Ptr makeRtp(TrackType type, uint16_t seq, uint32_t stamp, uint64_t ntp_ms) {
    auto pkt = RtpPacket::create();
    pkt->setCapacity(RtpPacket::kRtpTcpHeaderSize + RtpPacket::kRtpHeaderSize + 2);
    pkt->setSize(RtpPacket::kRtpTcpHeaderSize + RtpPacket::kRtpHeaderSize + 2);
    auto data = (uint8_t *)pkt->data();
    memset(data, 0, pkt->size());
    data[RtpPacket::kRtpTcpHeaderSize] = 0x80; // RTP v2
    data[RtpPacket::kRtpTcpHeaderSize + 1] = type == TrackVideo ? 96 : 8;
    auto header = pkt->getHeader();
    header->seq = htons(seq);
    header->stamp = htonl(stamp);
    header->ssrc = htonl(type == TrackVideo ? 1 : 2);
    pkt->type = type;
    pkt->sample_rate = type == TrackVideo ? 90000 : 8000;
    pkt->ntp_stamp = ntp_ms;
    return pkt;
}

// 원본 영상: 프레임마다 패킷 n 개(같은 timestamp), seq 는 이어진다.
struct Source {
    uint16_t seq;
    uint32_t stamp;
    uint64_t ntp = 1000000;
    Source(uint16_t s, uint32_t t) : seq(s), stamp(t) {}
    std::vector<RtpPacket::Ptr> frame(int packets, uint32_t step = kTick) {
        std::vector<RtpPacket::Ptr> out;
        for (int i = 0; i < packets; ++i) {
            out.emplace_back(makeRtp(TrackVideo, seq++, stamp, ntp));
        }
        stamp += step;
        ntp += step / 90;
        return out;
    }
};

struct Sent {
    std::vector<uint16_t> seq;
    std::vector<uint32_t> stamp;
    std::vector<uint64_t> ntp;
    void add(const RtpPacket::Ptr &p) {
        seq.push_back(p->getSeq());
        stamp.push_back(p->getStamp());
        ntp.push_back(p->ntp_stamp);
    }
};

void sendAll(RtpContinuity &st, const std::vector<std::vector<RtpPacket::Ptr>> &frames, Sent &sent) {
    for (auto &f : frames) {
        for (auto &p : f) {
            sent.add(st.rewrite(p));
        }
    }
}

bool seqContiguous(const std::vector<uint16_t> &v) {
    for (size_t i = 1; i < v.size(); ++i) {
        if ((uint16_t)(v[i - 1] + 1) != v[i]) {
            return false;
        }
    }
    return true;
}

// 같은 프레임(원본 timestamp 같음) 안에서는 같고, 프레임이 바뀌면 앞으로만 가는가(32비트 순환 고려)
bool stampsForward(const std::vector<uint32_t> &v) {
    for (size_t i = 1; i < v.size(); ++i) {
        if ((int32_t)(v[i] - v[i - 1]) < 0) {
            return false;
        }
    }
    return true;
}

void testLivePassThrough() {
    RtpContinuity st;
    Source src(100, 9000);
    auto f = src.frame(3);
    bool same = true;
    for (auto &p : f) {
        same = same && st.rewrite(p).get() == p.get();
    }
    expect(same && st.lastSeq() == 102 && st.lastStamp() == 9000, "live_pass_through_no_copy");
}

void testResendBasic() {
    RtpContinuity st;
    Source src(100, 90000);
    std::vector<std::vector<RtpPacket::Ptr>> gop;
    for (int i = 0; i < 5; ++i) {
        gop.emplace_back(src.frame(i == 0 ? 4 : 2)); // IDR 4패킷 + P 2패킷씩
    }
    Sent live;
    sendAll(st, gop, live);
    const uint16_t last_seq = st.lastSeq();
    const uint32_t last_stamp = st.lastStamp();
    const uint64_t last_ntp = live.ntp.back();

    expect(st.beginResend(), "resend_begin_ok");
    Sent resent;
    sendAll(st, gop, resent);
    expect(st.endResend(), "resend_end_sent");

    expect(resent.seq.size() == 12 && resent.seq.front() == (uint16_t)(last_seq + 1) && seqContiguous(resent.seq),
           "resend_seq_continues_after_last_sent");
    bool after = true;
    for (auto s : resent.stamp) {
        after = after && (int32_t)(s - last_stamp) > 0;
    }
    expect(after, "resend_stamp_after_last_sent");
    // 프레임별 1 tick: IDR 4패킷 = last+1, 다음 프레임 2패킷 = last+2 …, 마지막 = last+5
    expect(resent.stamp[0] == last_stamp + 1 && resent.stamp[3] == last_stamp + 1 && resent.stamp[4] == last_stamp + 2
               && resent.stamp.back() == last_stamp + 5 && stampsForward(resent.stamp),
           "resend_stamp_one_tick_per_frame_same_within_frame");
    bool ntp_kept = true;
    for (auto n : resent.ntp) {
        ntp_kept = ntp_kept && n == last_ntp;
    }
    expect(ntp_kept, "resend_ntp_is_last_live_ntp");
    // 공유 링버퍼 원본은 그대로(복사본에만 썼다)
    expect(gop[0][0]->getSeq() == 100 && gop[0][0]->getStamp() == 90000, "resend_does_not_touch_shared_packets");
    expect(st.resentPackets() == 12, "resend_packet_count");

    // 재전송 뒤 라이브: seq 는 재전송 끝 다음, timestamp 는 원래 시각(오프셋 0 이었으므로 원본 그대로)
    Sent after_live;
    sendAll(st, {src.frame(2), src.frame(2)}, after_live);
    expect(after_live.seq.front() == (uint16_t)(resent.seq.back() + 1) && seqContiguous(after_live.seq),
           "live_after_resend_seq_continues");
    expect(after_live.stamp.front() == last_stamp + kTick && after_live.stamp.back() == last_stamp + 2 * kTick
               && (int32_t)(after_live.stamp.front() - resent.stamp.back()) > 0,
           "live_after_resend_stamp_unchanged_and_after_resend");
    expect(after_live.ntp.front() == src.ntp - 2 * kTick / 90, "live_after_resend_ntp_is_live");
}

void testResendTwiceAndAudioUntouched() {
    RtpContinuity video, audio;
    Source src(500, 1000);
    std::vector<std::vector<RtpPacket::Ptr>> gop {src.frame(3), src.frame(1), src.frame(1)};
    Sent s;
    sendAll(video, gop, s);
    auto a = makeRtp(TrackAudio, 7, 800, 1000000);
    auto a_out = audio.rewrite(a);
    video.beginResend();
    Sent r1;
    sendAll(video, gop, r1);
    video.endResend();
    video.beginResend();
    Sent r2;
    sendAll(video, gop, r2);
    video.endResend();
    expect(r2.seq.front() == (uint16_t)(r1.seq.back() + 1) && (int32_t)(r2.stamp.front() - r1.stamp.back()) > 0,
           "second_resend_continues_first");
    auto a2 = audio.rewrite(makeRtp(TrackAudio, 8, 960, 1000020));
    expect(a_out.get() == a.get() && a2->getSeq() == 8 && a2->getStamp() == 960, "audio_state_untouched_by_video_resend");
}

void testSeqAndStampWrap() {
    RtpContinuity st;
    Source src(65533, 0xFFFFFFFFu - kTick); // 두 번째 프레임 = 0xFFFFFFFF → 재전송 timestamp 가 0 을 넘는다

    std::vector<std::vector<RtpPacket::Ptr>> gop {src.frame(2), src.frame(2)};
    Sent live;
    sendAll(st, gop, live);
    st.beginResend();
    Sent r;
    sendAll(st, gop, r);
    st.endResend();
    Sent after;
    sendAll(st, {src.frame(1)}, after);
    std::vector<uint16_t> all_seq = live.seq;
    all_seq.insert(all_seq.end(), r.seq.begin(), r.seq.end());
    all_seq.insert(all_seq.end(), after.seq.begin(), after.seq.end());
    std::vector<uint32_t> all_stamp = live.stamp;
    all_stamp.insert(all_stamp.end(), r.stamp.begin(), r.stamp.end());
    all_stamp.insert(all_stamp.end(), after.stamp.begin(), after.stamp.end());
    expect(seqContiguous(all_seq) && stampsForward(all_stamp), "resend_across_seq_and_stamp_wrap");
}

// 프레임 간격이 재전송 프레임 수보다 좁으면(초고속·이상 시각) 다음 라이브 timestamp 를 재전송 끝 뒤로 올린다.
void testFloorBump() {
    RtpContinuity st;
    Source src(10, 5000);
    std::vector<std::vector<RtpPacket::Ptr>> gop;
    for (int i = 0; i < 6; ++i) {
        gop.emplace_back(src.frame(1, 2)); // 2 tick 간격
    }
    Sent live;
    sendAll(st, gop, live);
    st.beginResend();
    Sent r;
    sendAll(st, gop, r);
    st.endResend();
    Sent after;
    sendAll(st, {src.frame(1, 2), src.frame(1, 2)}, after);
    expect(after.stamp[0] == r.stamp.back() + 1 && after.stamp[1] == after.stamp[0] + 2,
           "live_after_resend_bumped_past_resend_then_keeps_spacing");
}

// 링 기록이 마지막 프레임을 둘로 나눈 경우: 남은 조각은 재전송한 그 프레임과 같은 timestamp 여야 한다.
void testSplitLastFrameRemainder() {
    RtpContinuity st;
    Source src(1, 90000);
    std::vector<std::vector<RtpPacket::Ptr>> gop {src.frame(2), src.frame(2)};
    // 마지막 프레임의 앞 조각만 링에 들어갔다고 보고, 원본 같은 timestamp 의 남은 조각을 만든다
    auto last_ts = gop.back()[0]->getStamp();
    Sent live;
    sendAll(st, gop, live);
    st.beginResend();
    Sent r;
    sendAll(st, gop, r);
    st.endResend();
    auto remainder = makeRtp(TrackVideo, src.seq++, last_ts, src.ntp);
    auto out = st.rewrite(remainder);
    auto next = st.rewrite(makeRtp(TrackVideo, src.seq++, last_ts + kTick, src.ntp + 33));
    expect(out->getStamp() == r.stamp.back() && out->getSeq() == (uint16_t)(r.seq.back() + 1)
               && next->getStamp() == r.stamp.back() + kTick,
           "split_last_frame_remainder_keeps_resend_stamp");
}

void testResendAfterSwitch() {
    RtpContinuity st;
    Source a(100, 1000);
    Sent s;
    sendAll(st, {a.frame(2), a.frame(2)}, s);
    st.markSwitch();
    expect(!st.beginResend(), "no_resend_while_switch_pending");
    Source b(40000, 7000000); // 새 소스: 전혀 다른 seq·timestamp
    std::vector<std::vector<RtpPacket::Ptr>> gop {b.frame(3), b.frame(1)};
    Sent s2;
    sendAll(st, gop, s2);
    st.beginResend();
    Sent r;
    sendAll(st, gop, r);
    st.endResend();
    Sent after;
    sendAll(st, {b.frame(1)}, after);
    std::vector<uint16_t> all_seq = s.seq;
    all_seq.insert(all_seq.end(), s2.seq.begin(), s2.seq.end());
    all_seq.insert(all_seq.end(), r.seq.begin(), r.seq.end());
    all_seq.insert(all_seq.end(), after.seq.begin(), after.seq.end());
    std::vector<uint32_t> all_stamp = s.stamp;
    all_stamp.insert(all_stamp.end(), s2.stamp.begin(), s2.stamp.end());
    all_stamp.insert(all_stamp.end(), r.stamp.begin(), r.stamp.end());
    all_stamp.insert(all_stamp.end(), after.stamp.begin(), after.stamp.end());
    expect(seqContiguous(all_seq) && stampsForward(all_stamp) && after.stamp[0] == s2.stamp.back() + kTick,
           "resend_after_switch_keeps_switch_offset");
}

void testNoResendWithoutHistory() {
    RtpContinuity st;
    expect(!st.beginResend(), "no_resend_before_any_packet");
    RtpContinuity st2;
    st2.rewrite(makeRtp(TrackVideo, 1, 1, 1));
    st2.beginResend();
    expect(!st2.endResend(), "empty_resend_reports_nothing_sent");
    auto p = makeRtp(TrackVideo, 2, 1 + kTick, 2);
    expect(st2.rewrite(p).get() == p.get(), "empty_resend_keeps_live_pass_through");
}

void testGate() {
    KeyFrameRequestGate g;
    // 기준 없음(독자 붙이기 전): 첫 요청 허용
    bool first = g.onRequest(0, 1000);
    g.markAttached(0); // 재생 시작 GOP 송출
    bool r500 = g.onRequest(500, 1000);
    bool r999 = g.onRequest(999, 1000);
    bool r1000 = g.onRequest(1000, 1000);
    g.markAnswered(1000, 1000, 500); // 첫 응답: 백오프 = 기본 1000
    bool r1999 = g.onRequest(1999, 1000);
    bool r2000 = g.onRequest(2000, 1000);
    expect(first && !r500 && !r999 && r1000 && !r1999 && r2000, "gate_min_interval");
    expect(g.received == 6 && g.answered == 1 && g.throttled == 3, "gate_counts");

    // 하한: 0·음수·너무 작은 값은 200ms
    KeyFrameRequestGate z;
    z.markAttached(0);
    expect(!z.onRequest(199, 0) && z.onRequest(200, 0) && !z.onRequest(150, -5) && KeyFrameRequestGate::baseInterval(50) == 200,
           "gate_interval_floor_200ms");
}

// 실제 간격 = max(기본, 직전 GOP 길이, 연속 응답 백오프). 연속 응답이면 2배씩(상한 8초), 10초 조용하면 되돌림.
void testGateBackoff() {
    KeyFrameRequestGate g;
    uint64_t t = 0;
    g.markAnswered(t, 1000, 300);
    bool i1 = g.requiredInterval(1000) == 1000;
    t += 1000;
    g.markAnswered(t, 1000, 300);
    bool i2 = g.requiredInterval(1000) == 2000;
    t += 2000;
    g.markAnswered(t, 1000, 300);
    bool i3 = g.requiredInterval(1000) == 4000;
    t += 4000;
    g.markAnswered(t, 1000, 300);
    bool i4 = g.requiredInterval(1000) == 8000;
    t += 8000;
    g.markAnswered(t, 1000, 300);
    bool i5 = g.requiredInterval(1000) == 8000; // 상한
    expect(i1 && i2 && i3 && i4 && i5, "gate_backoff_doubles_to_8s_cap");
    expect(!g.onRequest(t + 7999, 1000) && g.onRequest(t + 8000, 1000), "gate_backoff_enforced");
    t += 10000; // 10초 조용함
    g.markAnswered(t, 1000, 300);
    expect(g.requiredInterval(1000) == 1000, "gate_backoff_resets_after_quiet_10s");

    KeyFrameRequestGate gop;
    gop.markAnswered(0, 1000, 2500); // 직전 재전송 GOP 2.5초
    expect(gop.requiredInterval(1000) == 2500 && !gop.onRequest(2499, 1000) && gop.onRequest(2500, 1000),
           "gate_interval_at_least_gop_length");
    KeyFrameRequestGate big;
    big.markAnswered(0, 1000, 60000);
    expect(big.requiredInterval(1000) == KeyFrameRequestGate::kMaxBackoffMs, "gate_gop_interval_capped_8s");
}

void testFirDecision() {
    expect(isVideoKeyFrameRequest(PSFBType::RTCP_PSFB_FIR, false, TrackInvalid)
               && isVideoKeyFrameRequest(PSFBType::RTCP_PSFB_FIR, true, TrackAudio),
           "fir_is_video_even_if_ssrc0_maps_to_audio");
    expect(isVideoKeyFrameRequest(PSFBType::RTCP_PSFB_PLI, true, TrackVideo)
               && !isVideoKeyFrameRequest(PSFBType::RTCP_PSFB_PLI, true, TrackAudio)
               && !isVideoKeyFrameRequest(PSFBType::RTCP_PSFB_PLI, false, TrackInvalid)
               && !isVideoKeyFrameRequest(PSFBType::RTCP_PSFB_REMB, true, TrackVideo),
           "pli_by_media_ssrc_track");
}

// B프레임 원본: 재전송 뒤 첫 라이브가 재전송 직전 송출보다 앞(표시 순서 역행)이면 오프셋을 올리지 않는다(누적 밀림 방지).
void testFloorIgnoresBFrameRegression() {
    RtpContinuity st;
    Source src(1, 90000);
    std::vector<std::vector<RtpPacket::Ptr>> gop {src.frame(2), src.frame(1)}; // 90000, 93000
    Sent live;
    sendAll(st, gop, live);
    st.beginResend();
    Sent r;
    sendAll(st, gop, r);
    st.endResend();
    // 다음 라이브가 B프레임(pts 91500 < 직전 송출 93000)
    auto b = st.rewrite(makeRtp(TrackVideo, src.seq++, 91500, src.ntp));
    auto p = st.rewrite(makeRtp(TrackVideo, src.seq++, 99000, src.ntp + 66));
    expect(b->getStamp() == 91500 && p->getStamp() == 99000 && b->getSeq() == (uint16_t)(r.seq.back() + 1),
           "floor_leaves_bframe_regression_unshifted");
}

// 링 독자의 flushGop 이 마지막 IDR 부터만 다시 내보내는가(RtspMediaSource 링: 최대 GOP 1개, 키 표시 = 묶음이 키프레임으로 시작).
using RtpList = std::shared_ptr<List<RtpPacket::Ptr>>;
RtpList listOf(const std::vector<RtpPacket::Ptr> &v) {
    auto l = std::make_shared<List<RtpPacket::Ptr>>();
    for (auto &p : v) {
        l->emplace_back(p);
    }
    return l;
}

void testRingFlushFromLastKey() {
    auto storage = std::make_shared<_RingStorage<RtpList>>(512, 1);
    Source src(1, 0);
    storage->write(listOf(src.frame(2)), true);  // GOP1 IDR
    storage->write(listOf(src.frame(1)), false);
    storage->write(listOf(src.frame(2)), true);  // GOP2 IDR (seq 4,5)
    storage->write(listOf(src.frame(1)), false);
    storage->write(listOf(src.frame(1)), false);
    _RingReader<RtpList> reader(storage);
    std::vector<bool> keys;
    std::vector<uint16_t> seqs;
    reader.setReadCB2([&](const RtpList &l, bool is_key) {
        keys.push_back(is_key);
        l->for_each([&](const RtpPacket::Ptr &p) { seqs.push_back(p->getSeq()); });
    });
    // setReadCB2 가 한 번 흘렸다 — 다시 flushGop(PLI 응답 경로)
    keys.clear();
    seqs.clear();
    reader.flushGop();
    expect(keys.size() == 3 && keys[0] && !keys[1] && seqs.front() == 4 && seqs.back() == 7, "ring_flush_starts_at_last_idr");

    // 첫 키프레임 전(시작 직후)의 캐시는 키프레임으로 시작하지 않는다 — 재생 쪽은 이것을 보고 재전송을 건너뛴다
    auto storage2 = std::make_shared<_RingStorage<RtpList>>(512, 1);
    storage2->write(listOf(src.frame(1)), false);
    _RingReader<RtpList> reader2(storage2);
    std::vector<bool> keys2;
    reader2.setReadCB2([&](const RtpList &, bool is_key) { keys2.push_back(is_key); });
    expect(keys2.size() == 1 && !keys2[0], "ring_cache_without_idr_detected");
}

// 통합 경로: 링 독자(flushGop) → GopResendPass(측정·송출) → RtpContinuity. WebRtcPlayer 독자 콜백과 같은 호출.
//   콜백: pass.active() 면 pass.onCacheItem(*pkt, is_key, _cont[TrackVideo], out) 후 sendBatch(out, true).
struct PlayerSim {
    std::shared_ptr<_RingStorage<RtpList>> storage = std::make_shared<_RingStorage<RtpList>>(512, 1);
    std::unique_ptr<_RingReader<RtpList>> reader;
    GopResendPass pass;
    RtpContinuity video, audio;
    std::vector<RtpPacket::Ptr> sent; // 송출된 패킷(라이브·재전송 순서대로)

    void attach() {
        reader.reset(new _RingReader<RtpList>(storage));
        reader->setReadCB2([this](const RtpList &pkt, bool is_key) { onRead(pkt, is_key); });
    }
    void onRead(const RtpList &pkt, bool is_key) {
        if (pass.active()) {
            std::vector<RtpPacket::Ptr> out;
            pass.onCacheItem(*pkt, is_key, video, out);
            sent.insert(sent.end(), out.begin(), out.end());
            return;
        }
        pkt->for_each([&](const RtpPacket::Ptr &rtp) { sent.push_back((rtp->type == TrackVideo ? video : audio).rewrite(rtp)); });
    }
    // 라이브 묶음 기록(분배기처럼: 독자에게 먼저 넘기고 저장소에 쓴다)
    void write(const std::vector<RtpPacket::Ptr> &v, bool is_key) {
        auto l = listOf(v);
        if (reader) {
            onRead(l, is_key);
        }
        storage->write(l, is_key);
    }
    // WebRtcPlayer::resendGopCache 와 같은 순서: 측정 → 판단 → 송출
    GopResendDecision resend(int64_t max_kb) {
        pass.begin(GopResendPass::kMeasure);
        reader->flushGop();
        pass.end();
        auto d = decideGopResend(pass, max_kb);
        if (d != GopResendDecision::kSend || !video.beginResend()) {
            return d;
        }
        pass.begin(GopResendPass::kSend);
        reader->flushGop();
        pass.end();
        video.endResend();
        return d;
    }
};

std::vector<RtpPacket::Ptr> withAudio(std::vector<RtpPacket::Ptr> v, uint16_t aseq, uint32_t astamp) {
    v.push_back(makeRtp(TrackAudio, aseq, astamp, 1000000));
    return v;
}

void testIntegrationResend() {
    PlayerSim p;
    Source src(1000, 180000);
    p.write(withAudio(src.frame(3), 1, 160), true); // 첫 IDR 전에 붙지 않게 먼저 키프레임
    p.attach();                                     // 재생 시작: 캐시 흘림(3 영상 + 1 음성)
    p.write(withAudio(src.frame(2), 2, 320), false);
    p.write(withAudio(src.frame(2), 3, 480), false);
    const size_t before = p.sent.size();
    const uint16_t last_seq = p.video.lastSeq();
    const uint32_t last_stamp = p.video.lastStamp();
    auto d = p.resend(2048);
    std::vector<RtpPacket::Ptr> resent(p.sent.begin() + before, p.sent.end());
    bool video_only = true;
    for (auto &r : resent) {
        video_only = video_only && r->type == TrackVideo;
    }
    expect(d == GopResendDecision::kSend && resent.size() == 7 && video_only, "integration_resend_video_only_from_last_idr");
    expect(p.pass.packets == 7 && p.pass.durationMs() == 2 * kTick / 90, "integration_measure_counts_video_and_gop_length");
    expect(resent.front()->getSeq() == (uint16_t)(last_seq + 1) && resent.front()->getStamp() == last_stamp + 1
               && resent.back()->getStamp() == last_stamp + 3,
           "integration_resend_seq_stamp_continue");
    // 재전송 뒤 라이브: 영상 seq 이어짐, 음성은 영향 없음
    p.write(withAudio(src.frame(1), 4, 640), false);
    auto live_v = p.sent[p.sent.size() - 2];
    auto live_a = p.sent.back();
    expect(live_v->getSeq() == (uint16_t)(resent.back()->getSeq() + 1) && live_v->getStamp() == last_stamp + kTick
               && live_a->getSeq() == 4 && live_a->getStamp() == 640,
           "integration_live_after_resend");
    // 크기 상한: 7패킷 x 30바이트 정도 → 상한 0KB 는 「없음」, 아주 작은 상한은 초과
    PlayerSim q;
    Source s2(1, 0);
    q.write(s2.frame(3), true);
    q.attach();
    const size_t q_before = q.sent.size();
    expect(decideGopResend(q.pass, 1) == GopResendDecision::kNoCache, "decision_without_measure_is_nocache");
    GopResendPass big;
    big.begin(GopResendPass::kMeasure);
    std::vector<RtpPacket::Ptr> unused;
    RtpContinuity dummy;
    std::vector<RtpPacket::Ptr> frame;
    for (int i = 0; i < 40; ++i) {
        auto pk = makeRtp(TrackVideo, (uint16_t)i, 0, 0);
        pk->setCapacity(1400);
        pk->setSize(1400);
        memset(pk->data(), 0, pk->size());
        pk->data()[RtpPacket::kRtpTcpHeaderSize] = (char)0x80;
        frame.push_back(pk);
    }
    big.onCacheItem(*listOf(frame), true, dummy, unused);
    big.end();
    expect(decideGopResend(big, 32) == GopResendDecision::kOversize && decideGopResend(big, 64) == GopResendDecision::kSend
               && decideGopResend(big, 0) == GopResendDecision::kSend,
           "decision_oversize_by_kb_cap");
    auto dq = q.resend(2048);
    expect(dq == GopResendDecision::kSend && q.sent.size() == q_before + 3, "integration_resend_small_cache");
}

// 첫 묶음이 키프레임이 아니면(첫 IDR 전) 측정·송출 모두 건너뛴다.
void testIntegrationNoIdr() {
    PlayerSim p;
    Source src(1, 0);
    p.attach();
    p.write(src.frame(2), false); // 시작 직후 키프레임 없는 캐시
    const size_t before = p.sent.size();
    auto d = p.resend(2048);
    expect(d == GopResendDecision::kNoCache && p.sent.size() == before && !p.video.resending(), "integration_skip_cache_without_idr");
    // 패스가 끝나면 콜백은 다시 라이브 경로(재전송 플래그 해제)
    p.write(src.frame(1), false);
    expect(!p.pass.active() && p.sent.size() == before + 1, "integration_pass_flag_cleared_after_resend");
}

// 페이싱 대기열: 예약 작업이 뒤바뀌어 불려도 앞 묶음부터 순서대로 나간다. 예정 시각은 단조 증가로 맞춘다.
void testPacedQueueOrder() {
    PacedSendQueue q;
    auto mk = [](uint16_t s) { return std::vector<RtpPacket::Ptr> { makeRtp(TrackVideo, s, 0, 0) }; };
    q.push(1000, mk(1));
    q.push(2000, mk(2));
    auto clamped = q.push(1500, mk(3)); // 라이브가 재전송 뒤에 줄 섬 — 앞 묶음보다 앞서지 않게
    q.push(3000, mk(4));
    std::vector<uint16_t> order;
    auto send = [&](std::vector<RtpPacket::Ptr> &v) { order.push_back(v[0]->getSeq()); };
    q.drain(2000, send); // 2000 작업이 먼저 불림 → 1,2,3(=2000 으로 올림)
    q.drain(1000, send); // 늦게 불린 1000 작업 → 할 일 없음
    q.drain(3000, send);
    expect(clamped == 2000 && order == std::vector<uint16_t>({ 1, 2, 3, 4 }) && q.empty(), "paced_queue_keeps_order");
}

// 비용 측정(판정 없음): 첫 재전송 뒤 이 세션은 패킷마다 복사·재작성한다. 1200바이트 패킷 하나에 드는 시간을 찍는다.
void measureCopyCost() {
    constexpr int kN = 20000; // 약 24MB
    std::vector<RtpPacket::Ptr> pkts;
    pkts.reserve(kN);
    for (int i = 0; i < kN; ++i) {
        auto pk = RtpPacket::create();
        pk->setCapacity(RtpPacket::kRtpTcpHeaderSize + 1200);
        pk->setSize(RtpPacket::kRtpTcpHeaderSize + 1200);
        memset(pk->data(), 0, pk->size());
        pk->data()[RtpPacket::kRtpTcpHeaderSize] = (char)0x80;
        pk->getHeader()->seq = htons((uint16_t)i);
        pk->getHeader()->stamp = htonl((uint32_t)(i / 4) * kTick);
        pk->type = TrackVideo;
        pk->sample_rate = 90000;
        pkts.push_back(pk);
    }
    auto run = [&](bool rebased) {
        RtpContinuity st;
        st.rewrite(pkts[0]);
        if (rebased) {
            st.beginResend();
            st.rewrite(pkts[0]);
            st.endResend();
        }
        auto t0 = std::chrono::steady_clock::now();
        uint64_t sink = 0;
        for (int i = 1; i < kN; ++i) {
            sink += st.rewrite(pkts[i])->getSeq();
        }
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        std::cout << (rebased ? "copy" : "pass") << "_ns_per_packet=" << (double)ns / (kN - 1) << " (sink " << sink % 7 << ")\n";
    };
    run(false);
    run(true);
}

} // namespace

int main() {
    testLivePassThrough();
    testResendBasic();
    testResendTwiceAndAudioUntouched();
    testSeqAndStampWrap();
    testFloorBump();
    testSplitLastFrameRemainder();
    testResendAfterSwitch();
    testNoResendWithoutHistory();
    testGate();
    testGateBackoff();
    testFirDecision();
    testFloorIgnoresBFrameRegression();
    testRingFlushFromLastKey();
    testIntegrationResend();
    testIntegrationNoIdr();
    testPacedQueueOrder();
    measureCopyCost();
    std::cout << "failures=" << failures << '\n';
    return failures ? 1 : 0;
}
