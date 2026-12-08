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
#include "Rtsp/Rtsp.h"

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
 *      (원래 +1 프레임 간격)이 재전송 구간보다 뒤에 오고 지연·음성 동기가 그대로다. 그래도 겹치면(초고속 프레임 등)
 *      재전송 뒤 첫 라이브 패킷에서 오프셋을 재전송 끝 + 1 로 올린다.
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
                uint32_t mapped = rtp->getStamp() + _stamp_offset;
                if ((int32_t)(mapped - _last_stamp) <= 0) {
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
    uint32_t _resend_src_stamp = 0; // 재전송 중인(또는 마지막으로 재전송한) 프레임의 원본 timestamp
    uint64_t _resend_ntp = 0;       // 재전송 복사본에 쓸 NTP(재전송 직전 라이브 패킷의 NTP)
    uint64_t _resent_packets = 0;   // 누적 재전송 패킷 수(세션 요약 로그용)
};

/**
 * 세션 하나의 키프레임 요청(PLI/FIR) 응답 간격 제한·집계.
 * 응답(재전송) 또는 GOP 캐시 송출(재생 시작·교체) 뒤 min_interval_ms 안에 온 요청은 무시하고 센다 —
 * 시청 시작 직후 브라우저가 보내는 PLI 에 같은 GOP 를 다시 보내지 않고, 손실이 이어질 때 재전송 대역이 몰리지 않게 한다.
 */
class KeyFrameRequestGate {
public:
    uint64_t received = 0;  // 받은 PLI/FIR 수
    uint64_t answered = 0;  // GOP 캐시 재전송으로 응답한 수
    uint64_t throttled = 0; // 최소 간격 안이라 무시한 수
    uint64_t skipped = 0;   // 응답하려 했으나 보낼 것이 없던 수(캐시에 IDR 없음·송출 불가·기능 꺼짐)

    // 요청 하나를 받았다. 응답해도 되면 true.
    bool onRequest(uint64_t now_ms, uint64_t min_interval_ms) {
        ++received;
        if (_has_last && now_ms - _last_ms < min_interval_ms) {
            ++throttled;
            return false;
        }
        return true;
    }

    // GOP 캐시를 보냈다(재전송 응답이면 answered 도 센다). 다음 요청의 간격 기준이 된다.
    void markSent(uint64_t now_ms, bool is_answer) {
        _has_last = true;
        _last_ms = now_ms;
        if (is_answer) {
            ++answered;
        }
    }

private:
    bool _has_last = false;
    uint64_t _last_ms = 0;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_WEBRTCPLAYERCONTINUITY_H
