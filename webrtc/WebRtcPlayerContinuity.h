/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// EdgeFlow: WHEP 시청자 송출 RTP 의 seq·timestamp 재작성과 키프레임 요청(PLI/FIR) 응답 간격 제한.
// WebRtcPlayer 가 쓰고, 소켓·poller 없이 단위 시험(tests/test_webrtc_pli_resend.cpp)이 같은 코드를 부른다.
// 설계·근거: docs/LIVE_STREAMING_PROTOCOL.md 「WHEP PLI 응답」(상위 저장소).

#ifndef ZLMEDIAKIT_WEBRTCPLAYERCONTINUITY_H
#define ZLMEDIAKIT_WEBRTCPLAYERCONTINUITY_H

#include <cstdint>
#include <deque>
#include <vector>
#include "Rtsp/Rtsp.h"
#include "Rtcp/Rtcp.h"

namespace mediakit {

/**
 * 시청자 한 명·트랙 타입 하나(영상 또는 음성)의 송출 연속성 상태.
 *
 * 1) 세션 유지 교체(switchSource, markSwitch): 새 소스의 첫 패킷을 이전 마지막 seq+1, 이전 마지막 timestamp + 실제 경과
 *    (NTP 차, 20 ms~2 s 로 제한)에 이어 붙인다.
 * 2) PLI 응답 재전송(beginResend → rewrite… → endResend): GOP 캐시(마지막 IDR 부터 지금까지)를 이 시청자에게만 다시 보낸다.
 *    - seq: 재전송 첫 패킷을 이미 보낸 마지막 seq+1 로 잇는다. 캐시는 원본 seq 가 이어진 구간이고 그 끝은 방금 보낸 패킷이므로,
 *      같은 오프셋이 재전송 뒤 라이브 패킷까지 그대로 이어진다(브라우저는 새 프레임으로 받는다 — 같은 seq 로 다시 보내면
 *      중복으로 버리고, libwebrtc 프레임 버퍼는 이미 디코드한 프레임 id(seq 기반)보다 작은 프레임을 버린다).
 *    - timestamp: 재전송 프레임은 원본 시각(최대 GOP 길이만큼 과거)을 쓰지 않는다. 과거 시각이면 수신기의 렌더 시각이
 *      과거로 계산돼 늦은 프레임으로 버려지거나 시각 추정기가 흔들린다. 대신 이미 보낸 마지막 timestamp 바로 뒤에
 *      프레임마다 1 tick 씩 붙인다(재전송 GOP 전체가 1 프레임 간격보다 훨씬 짧은 구간에 들어가 곧바로 디코드·표시되고
 *      마지막 재전송 프레임 = 방금 보낸 최신 화면). 라이브 timestamp 오프셋은 바꾸지 않으므로 다음 라이브 프레임
 *      (원래 +1 프레임 간격)이 재전송 구간보다 뒤에 오고 지연·음성 동기가 그대로다. 그래도 재전송 구간 안에 떨어지면(초고속 프레임 등)
 *      재전송 뒤 첫 라이브 패킷에서 오프셋을 재전송 끝 + 1 로 올린다. 재전송 직전 송출 이하(B프레임 표시 순서 역행)는 그대로 둔다.
 *    - ntp_stamp: 재전송 복사본은 재전송 직전 라이브 패킷의 NTP 를 쓴다(RTCP SR 의 RTP↔NTP 대응이 과거로 튀지 않게).
 *    - 음성은 재전송하지 않는다(호출자가 영상만 넘긴다) — 음성은 디코드 의존이 없고 다시 보내면 소리가 겹친다.
 */
class RtpContinuity {
public:
    bool hasLast() const { return _has_last; }
    uint16_t lastSeq() const { return _last_seq; }
    uint32_t lastStamp() const { return _last_stamp; }
    bool resending() const { return _resending; }
    uint64_t resentPackets() const { return _resent_packets; }

    // 세션 유지 교체 직후: 다음 패킷에서 오프셋을 다시 계산한다.
    void markSwitch() {
        if (_has_last) {
            _pending_rebase = true;
        }
    }

    // PLI 응답 재전송 시작. 이을 기준(보낸 패킷)이 없거나 교체 직후 아직 새 소스를 보내지 않았으면 false.
    bool beginResend() {
        if (!_has_last || _pending_rebase || _resending) {
            return false;
        }
        _resending = true;
        _resend_started = false;
        _resend_ntp = _last_ntp;
        _resend_base = _last_stamp;
        return true;
    }

    // 재전송 끝. 실제로 보낸 패킷이 있으면 true 이고, 다음 라이브 패킷의 timestamp 가 재전송 구간 뒤에 오게 한다.
    bool endResend() {
        bool sent = _resending && _resend_started;
        _resending = false;
        _resend_started = false;
        _floor_pending = sent;
        return sent;
    }

    RtpPacket::Ptr rewrite(const RtpPacket::Ptr &rtp) {
        if (_resending) {
            return rewriteResend(rtp);
        }
        if (_pending_rebase) {
            // 교체 뒤 첫 패킷: 이전 마지막 seq+1, 이전 마지막 timestamp + 실제 경과(NTP 차, 20 ms~2 s 로 제한)에 이어 붙인다
            _pending_rebase = false;
            _floor_pending = false;
            _rebased = true;
            _seq_offset = (uint16_t)((uint16_t)(_last_seq + 1) - rtp->getSeq());
            uint32_t rate = rtp->sample_rate ? rtp->sample_rate : 90000;
            uint64_t gap_ms = (_last_ntp && rtp->ntp_stamp > _last_ntp) ? rtp->ntp_stamp - _last_ntp : 0;
            uint64_t step = gap_ms * rate / 1000;
            uint64_t min_step = rate / 50, max_step = (uint64_t)rate * 2;
            if (step < min_step) step = min_step;
            if (step > max_step) step = max_step;
            _stamp_offset = (uint32_t)(_last_stamp + (uint32_t)step) - rtp->getStamp();
        }
        if (_floor_pending) {
            // 재전송 뒤 첫 라이브 패킷: timestamp 가 재전송 구간(마지막 = _last_stamp)보다 뒤여야 한다.
            _floor_pending = false;
            if (rtp->getStamp() == _resend_src_stamp) {
                // 재전송한 마지막 프레임의 남은 조각(링 기록이 한 프레임을 둘로 나눈 경우) — 같은 프레임이므로 같은 timestamp.
                _stamp_offset = _last_stamp - rtp->getStamp();
                _rebased = true;
            } else {
                // 재전송 구간 (재전송 직전 마지막 송출, 재전송 끝] 안에 떨어질 때만 끝+1 로 올린다. 그보다 앞(재전송 직전 송출 이하)은
                // B프레임 원본의 표시 순서 역행 같은 원래 시각이라 그대로 둔다 — 여기서 올리면 오프셋이 재전송마다 쌓여 시각이 밀린다.
                uint32_t mapped = rtp->getStamp() + _stamp_offset;
                if ((int32_t)(mapped - _resend_base) > 0 && (int32_t)(mapped - _last_stamp) <= 0) {
                    _stamp_offset += _last_stamp + 1 - mapped;
                    _rebased = true;
                }
            }
        }
        RtpPacket::Ptr out = rtp;
        if (_rebased) {
            out = copyWith(rtp, (uint16_t)(rtp->getSeq() + _seq_offset), rtp->getStamp() + _stamp_offset, rtp->ntp_stamp);
        }
        _last_seq = out->getSeq();
        _last_stamp = out->getStamp();
        _last_ntp = rtp->ntp_stamp;
        _has_last = true;
        return out;
    }

private:
    RtpPacket::Ptr rewriteResend(const RtpPacket::Ptr &rtp) {
        if (!_resend_started) {
            // 재전송 첫 패킷(마지막 IDR 의 첫 패킷): seq 는 이미 보낸 마지막 seq 다음, timestamp 는 마지막 timestamp + 1.
            _resend_started = true;
            _seq_offset = (uint16_t)((uint16_t)(_last_seq + 1) - rtp->getSeq());
            _resend_src_stamp = rtp->getStamp();
            _last_stamp += 1;
        } else if (rtp->getStamp() != _resend_src_stamp) {
            // 다음 프레임: 1 tick 뒤(같은 프레임의 패킷은 같은 timestamp)
            _resend_src_stamp = rtp->getStamp();
            _last_stamp += 1;
        }
        _rebased = true;
        auto out = copyWith(rtp, (uint16_t)(rtp->getSeq() + _seq_offset), _last_stamp, _resend_ntp);
        _last_seq = out->getSeq();
        ++_resent_packets;
        return out;
    }

    // 링버퍼 패킷은 다른 시청자와 공유되므로 복사본에만 쓴다
    static RtpPacket::Ptr copyWith(const RtpPacket::Ptr &rtp, uint16_t seq, uint32_t stamp, uint64_t ntp) {
        auto out = RtpPacket::create();
        out->assign(rtp->data(), rtp->size());
        out->type = rtp->type;
        out->sample_rate = rtp->sample_rate;
        out->ntp_stamp = ntp;
        out->track_index = rtp->track_index;
        auto header = out->getHeader();
        header->seq = htons(seq);
        header->stamp = htonl(stamp);
        return out;
    }

private:
    bool _has_last = false;       // 이 타입으로 보낸 패킷이 있는지
    bool _pending_rebase = false; // 교체 직후 — 다음 패킷에서 오프셋을 계산한다
    bool _rebased = false;        // 오프셋 적용 중(모든 패킷을 복사·재작성)
    bool _resending = false;      // PLI 응답 재전송 중
    bool _resend_started = false; // 재전송에서 첫 패킷을 보냈는지
    bool _floor_pending = false;  // 재전송 뒤 첫 라이브 패킷의 timestamp 를 재전송 구간 뒤로 맞춰야 한다
    uint16_t _last_seq = 0;
    uint32_t _last_stamp = 0;
    uint64_t _last_ntp = 0;
    uint16_t _seq_offset = 0;
    uint32_t _stamp_offset = 0;
    uint32_t _resend_base = 0;      // 재전송 직전 마지막 송출 timestamp(재전송 구간의 앞 끝, 겹침 보정 판정용)
    uint32_t _resend_src_stamp = 0; // 재전송 중인(또는 마지막으로 재전송한) 프레임의 원본 timestamp
    uint64_t _resend_ntp = 0;       // 재전송 복사본에 쓸 NTP(재전송 직전 라이브 패킷의 NTP)
    uint64_t _resent_packets = 0;   // 누적 재전송 패킷 수(세션 요약 로그용)
};

// 키프레임 요청이 영상 요청인가. FIR 은 영상 전용 요청이고 헤더의 media ssrc 가 0(대상 ssrc 는 FCI, RFC 5104)이라
// ssrc 로 찾지 않고 영상으로 본다 — 0 이 음성 트랙을 가리키는 경우에도 오판하지 않게. PLI 는 media ssrc 가 가리키는 트랙으로 판정.
inline bool isVideoKeyFrameRequest(PSFBType fmt, bool ssrc_found, TrackType ssrc_type) {
    if (fmt == PSFBType::RTCP_PSFB_FIR) {
        return true;
    }
    return fmt == PSFBType::RTCP_PSFB_PLI && ssrc_found && ssrc_type == TrackVideo;
}

/**
 * 세션 하나의 키프레임 요청(PLI/FIR) 응답 간격 제한·집계.
 * 응답(재전송) 또는 GOP 캐시 송출(재생 시작·교체) 뒤 필요한 간격 안에 온 요청은 무시하고 센다 —
 * 시청 시작 직후 브라우저가 보내는 PLI 에 같은 GOP 를 다시 보내지 않고, 손실이 이어질 때 재전송 대역이 몰리지 않게 한다.
 * 필요한 간격 = max(기본 간격, 직전 재전송 GOP 길이, 연속 응답 백오프).
 *  - 기본 간격 = rtc.pliMinIntervalMs, 하한 kMinIntervalFloorMs(0 이하·너무 작은 값은 하한으로).
 *  - 연속 응답 백오프: 직전 응답 뒤 kQuietResetMs 안에 다시 응답하면 백오프를 2배(상한 kMaxBackoffMs),
 *    kQuietResetMs 넘게 응답이 없었으면 기본 간격으로 되돌린다.
 */
class KeyFrameRequestGate {
public:
    static constexpr uint64_t kMinIntervalFloorMs = 200;
    static constexpr uint64_t kMaxBackoffMs = 8000;
    static constexpr uint64_t kQuietResetMs = 10000;

    uint64_t received = 0;  // 받은 PLI/FIR 수
    uint64_t answered = 0;  // GOP 캐시 재전송으로 응답한 수
    uint64_t throttled = 0; // 필요한 간격 안이라 무시한 수
    uint64_t skipped = 0;   // 응답하려 했으나 보내지 않은 수(캐시에 IDR 없음·송출 불가·기능 꺼짐·B프레임 필터)
    uint64_t oversize = 0;  // 캐시가 크기 상한(rtc.pliResendMaxKB)을 넘어 보내지 않은 수

    static uint64_t baseInterval(int64_t configured_ms) {
        return configured_ms < (int64_t)kMinIntervalFloorMs ? kMinIntervalFloorMs : (uint64_t)configured_ms;
    }

    // 지금 요구되는 간격(ms)
    uint64_t requiredInterval(int64_t configured_ms) const {
        uint64_t need = baseInterval(configured_ms);
        if (_backoff_ms > need) need = _backoff_ms;
        if (_gop_ms > need) need = _gop_ms;
        return need;
    }

    // 요청 하나를 받았다. 응답해도 되면 true.
    bool onRequest(uint64_t now_ms, int64_t configured_ms) {
        ++received;
        if (_has_last && now_ms - _last_ms < requiredInterval(configured_ms)) {
            ++throttled;
            return false;
        }
        return true;
    }

    // 재생 시작·교체로 GOP 캐시를 보냈다(응답 아님). 다음 요청의 간격 기준만 된다.
    void markAttached(uint64_t now_ms) {
        _has_last = true;
        _last_ms = now_ms;
    }

    // 재전송으로 응답했다. gop_ms = 보낸 GOP 의 길이(원본 timestamp 폭).
    void markAnswered(uint64_t now_ms, int64_t configured_ms, uint64_t gop_ms) {
        uint64_t base = baseInterval(configured_ms);
        if (_has_answer && now_ms - _last_answer_ms < kQuietResetMs) {
            uint64_t prev = _backoff_ms > base ? _backoff_ms : base;
            _backoff_ms = prev * 2 > kMaxBackoffMs ? kMaxBackoffMs : prev * 2;
        } else {
            _backoff_ms = base;
        }
        _gop_ms = gop_ms > kMaxBackoffMs ? kMaxBackoffMs : gop_ms;
        _has_answer = true;
        _last_answer_ms = now_ms;
        _has_last = true;
        _last_ms = now_ms;
        ++answered;
    }

private:
    bool _has_last = false;      // 간격 기준 시각이 있는가
    uint64_t _last_ms = 0;       // 마지막 GOP 송출(재전송·재생 시작) 시각
    bool _has_answer = false;
    uint64_t _last_answer_ms = 0;
    uint64_t _backoff_ms = 0;    // 연속 응답 백오프
    uint64_t _gop_ms = 0;        // 직전 재전송 GOP 길이
};

/**
 * PLI 응답 재전송의 한 패스(측정 또는 송출). 링 독자의 flushGop 이 캐시 묶음을 하나씩 넘기면 onCacheItem 으로 처리한다.
 *  - 첫 묶음이 키프레임이 아니면(첫 IDR 전·캐시 넘침) 이번 패스 전체를 건너뛴다(디코더가 회복할 수 없다).
 *  - 음성은 다루지 않는다(디코드 의존이 없고 다시 보내면 소리가 겹친다).
 *  - 측정: 영상 패킷 수·바이트·원본 timestamp 폭을 센다(크기 상한·간격 판단용, 보내지 않음).
 *  - 송출: 영상 패킷을 video.rewrite(재전송 규칙)로 복사·재작성해 out 에 담는다.
 */
class GopResendPass {
public:
    enum Mode { kNone, kMeasure, kSend };

    void begin(Mode mode) {
        _mode = mode;
        _first = true;
        _valid = false;
        if (mode == kMeasure) {
            packets = bytes = 0;
            _has_stamp = false;
            _first_stamp = _last_stamp = 0;
            _rate = 90000;
        }
    }
    void end() { _mode = kNone; }
    Mode mode() const { return _mode; }
    bool active() const { return _mode != kNone; }
    bool valid() const { return _valid; }

    template <typename PacketList>
    void onCacheItem(const PacketList &pkt, bool is_key, RtpContinuity &video, std::vector<RtpPacket::Ptr> &out) {
        if (_first) {
            _first = false;
            _valid = is_key;
        }
        if (!_valid) {
            return;
        }
        pkt.for_each([&](const RtpPacket::Ptr &rtp) {
            if (rtp->type != TrackVideo) {
                return;
            }
            if (_mode == kMeasure) {
                ++packets;
                bytes += rtp->size();
                if (!_has_stamp) {
                    _has_stamp = true;
                    _first_stamp = rtp->getStamp();
                    if (rtp->sample_rate) {
                        _rate = rtp->sample_rate;
                    }
                }
                _last_stamp = rtp->getStamp();
            } else if (_mode == kSend) {
                out.emplace_back(video.rewrite(rtp));
            }
        });
    }

    // 측정한 GOP 의 원본 timestamp 폭(ms, 첫 IDR ~ 마지막 프레임). 역행(B프레임 등)이면 0.
    uint64_t durationMs() const {
        if (!_has_stamp) {
            return 0;
        }
        int32_t span = (int32_t)(_last_stamp - _first_stamp);
        return span > 0 ? (uint64_t)span * 1000 / _rate : 0;
    }

    uint64_t packets = 0; // 측정: 영상 패킷 수
    uint64_t bytes = 0;   // 측정: 영상 바이트

private:
    Mode _mode = kNone;
    bool _first = true;
    bool _valid = false;
    bool _has_stamp = false;
    uint32_t _first_stamp = 0;
    uint32_t _last_stamp = 0;
    uint32_t _rate = 90000;
};

// 측정 결과로 재전송 여부를 정한다. max_kb 가 0 이하면 크기 상한 없음.
enum class GopResendDecision { kSend, kNoCache, kOversize };
inline GopResendDecision decideGopResend(const GopResendPass &measured, int64_t max_kb) {
    if (!measured.valid() || measured.packets == 0) {
        return GopResendDecision::kNoCache;
    }
    if (max_kb > 0 && measured.bytes > (uint64_t)max_kb * 1024) {
        return GopResendDecision::kOversize;
    }
    return GopResendDecision::kSend;
}

/**
 * 시청자별 페이싱 송출 대기열(순서 보장). 페이싱으로 시간차를 둔 묶음이 아직 남아 있으면 그 뒤 묶음(라이브 포함)도
 * 즉시 보내지 않고 대기열 뒤에 줄 세운다. 예약 작업이 늦게·순서가 바뀌어 불려도 「자기 예정 시각 이하의 앞 묶음부터」
 * 꺼내 보내므로 seq 순서가 뒤바뀌지 않는다(예약 시각은 대기열 안에서 단조 증가).
 */
class PacedSendQueue {
public:
    struct Group {
        uint64_t due_us;
        std::vector<RtpPacket::Ptr> packets;
    };
    bool empty() const { return _groups.empty(); }
    size_t size() const { return _groups.size(); }
    // 대기열 마지막 예정 시각(없으면 0)
    uint64_t lastDue() const { return _groups.empty() ? 0 : _groups.back().due_us; }

    // 묶음을 넣는다. 예정 시각은 앞 묶음보다 앞서지 않게 올린다. 실제 넣은 예정 시각을 돌려준다.
    uint64_t push(uint64_t due_us, std::vector<RtpPacket::Ptr> packets) {
        if (!_groups.empty() && due_us < _groups.back().due_us) {
            due_us = _groups.back().due_us;
        }
        _groups.push_back(Group { due_us, std::move(packets) });
        return due_us;
    }

    // 예정 시각이 upto_us 이하인 앞 묶음들을 순서대로 꺼낸다.
    template <typename Send>
    void drain(uint64_t upto_us, Send &&send) {
        while (!_groups.empty() && _groups.front().due_us <= upto_us) {
            auto group = std::move(_groups.front());
            _groups.pop_front();
            send(group.packets);
        }
    }

private:
    std::deque<Group> _groups;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_WEBRTCPLAYERCONTINUITY_H
