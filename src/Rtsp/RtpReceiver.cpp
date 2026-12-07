/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "Common/config.h"
#include "RtpReceiver.h"

namespace mediakit {

RtpTrack::RtpTrack() {
    setOnSort([this](uint16_t seq, RtpPacket::Ptr packet) {
        onRtpSorted(std::move(packet));
    });
}

uint32_t RtpTrack::getSSRC() const {
    return _ssrc;
}

void RtpTrack::clear() {
    resetDirectStamp();
    _ntp_stamp.resetContinuousAnchor();
    _ssrc = 0;
    _ssrc_alive.resetTime();
    PacketSortor<RtpPacket::Ptr>::clear();
}

RtpPacket::Ptr RtpTrack::inputRtp(TrackType type, int sample_rate, uint8_t *ptr, size_t len) {
    if (len < RtpPacket::kRtpHeaderSize) {
        throw BadRtpException("rtp size less than 12");
    }
    GET_CONFIG(uint32_t, rtpMaxSize, Rtp::kRtpMaxSize);
    if (len > 1024 * rtpMaxSize) {
        WarnL << "超大的rtp包:" << len << " > " << 1024 * rtpMaxSize;
        return nullptr;
    }
    if (!sample_rate) {
        // 无法把时间戳转换成毫秒  [AUTO-TRANSLATED:ec2d97b6]
        // Unable to convert timestamp to milliseconds
        return nullptr;
    }
    RtpHeader *header = (RtpHeader *) ptr;
    if (header->version != RtpPacket::kRtpVersion) {
        WarnL << "invalid rtp version:" << (int) header->version;
        return nullptr;
    }
    if (header->getPayloadSize(len) < 0) {
        // rtp有效负载小于0，非法  [AUTO-TRANSLATED:07eb3ec3]
        // RTP payload is less than 0, illegal
        throw BadRtpException("invalid rtp payload size");
    }

    // 比对缓存ssrc  [AUTO-TRANSLATED:206cb66f]
    // Compare cache ssrc
    auto ssrc = ntohl(header->ssrc);

    if (_pt == 0xFF) {
        _pt = header->pt;
    } else if (header->pt != _pt) {
        //TraceL << "rtp pt mismatch:" << (int) header->pt << " !=" << (int) _pt;
        return nullptr;
    }

    if (!_ssrc) {
        // 记录并锁定ssrc  [AUTO-TRANSLATED:29452029]
        // Record and lock ssrc
        _ssrc = ssrc;
        _ssrc_alive.resetTime();
    } else if (_ssrc == ssrc) {
        // ssrc匹配正确,刷新计时器  [AUTO-TRANSLATED:266518e6]
        // SSRC matches correctly, refresh timer
        _ssrc_alive.resetTime();
    } else {
        // ssrc错误  [AUTO-TRANSLATED:b967d497]
        // SSRC error
        if (_ssrc_alive.elapsedTime() < 3 * 1000) {
            // 接收正确ssrc的rtp在10秒内，那么我们认为存在多路rtp,忽略掉ssrc不匹配的rtp  [AUTO-TRANSLATED:2f98c2b5]
            // If the RTP with the correct SSRC is received within 10 seconds, we consider it to be multi-path RTP, and ignore the RTP with mismatched SSRC
            WarnL << "ssrc mismatch, rtp dropped:" << ssrc << " != " << _ssrc;
            return nullptr;
        }
        InfoL << "rtp ssrc changed:" << _ssrc << " -> " << ssrc;
        // 출처가 새로 시작해 RTP 기준이 바뀌었다 — 직접 모드의 펼침도 새 값에서 다시 시작한다.
        resetDirectStamp();
        _ntp_stamp.resetContinuousAnchor();
        _ssrc = ssrc;
        _ssrc_alive.resetTime();
    }

    auto rtp = RtpPacket::create();
    // 需要添加4个字节的rtp over tcp头  [AUTO-TRANSLATED:a37d639b]
    // Need to add 4 bytes of RTP over TCP header
    rtp->setCapacity(RtpPacket::kRtpTcpHeaderSize + len);
    rtp->setSize(RtpPacket::kRtpTcpHeaderSize + len);
    rtp->sample_rate = sample_rate;
    rtp->type = type;

    // 赋值4个字节的rtp over tcp头  [AUTO-TRANSLATED:eeb990a9]
    // Assign 4 bytes of RTP over TCP header
    uint8_t *data = (uint8_t *) rtp->data();
    data[0] = '$';
    data[1] = 2 * type;
    data[2] = (len >> 8) & 0xFF;
    data[3] = len & 0xFF;
    // 拷贝rtp  [AUTO-TRANSLATED:3a2466c2]
    // Copy RTP
    memcpy(&data[4], ptr, len);
    if (_direct_stamp) {
        // RTP 시간표 직접: SR·NTP 를 쓰지 않고 펼친 RTP 를 ms 로 바꾼다(90kHz 면 ÷90).
        // 이 서버 인코더가 pts×90 으로 RTP 를 다시 만들 때 출처 RTP 의 하위 32비트가 그대로 나오게 하려는 것이다.
        rtp->ntp_stamp = unwrapDirectStamp(rtp->getStamp()) * uint64_t(1000) / sample_rate;
    } else if (_disable_ntp) {
        // 不支持ntp时间戳，例如国标推流，那么直接使用rtp时间戳  [AUTO-TRANSLATED:20085979]
        // Does not support NTP timestamp, such as national standard streaming, so directly use RTP timestamp
        rtp->ntp_stamp = rtp->getStamp() * uint64_t(1000) / sample_rate;
    } else {
        // 设置ntp时间戳  [AUTO-TRANSLATED:5e60d5cf]
        // Set NTP timestamp
        rtp->ntp_stamp = _ntp_stamp.getNtpStamp(rtp->getStamp(), sample_rate);
    }
    onBeforeRtpSorted(rtp);
    sortPacket(rtp->getSeq(), rtp);
    return rtp;
}

uint64_t RtpTrack::unwrapDirectStamp(uint32_t rtp_stamp) {
    if (!_direct_started) {
        // 첫 패킷의 RTP 값을 그대로 기준으로 삼는다(랩 횟수 0).
        _direct_started = true;
        _direct_ref32 = rtp_stamp;
        _direct_ref64 = rtp_stamp;
        return rtp_stamp;
    }
    auto ext = _direct_ref64 + static_cast<int32_t>(rtp_stamp - _direct_ref32);
    if (ext < 0) {
        // 첫 값 근처에서 뒤로 간 패킷(B프레임 등) — 0 아래로 내려가지 않게 한다.
        ext = 0;
    }
    if (ext > _direct_ref64) {
        _direct_ref64 = ext;
        _direct_ref32 = rtp_stamp;
    }
    return static_cast<uint64_t>(ext);
}

void RtpTrack::setNtpStamp(uint32_t rtp_stamp, uint64_t ntp_stamp_ms, bool continuous) {
    if (_direct_stamp) {
        // 직접 모드는 SR 이 기준을 바꾸지 못한다.
        return;
    }
    if (continuous) {
        // 라이브 연속 경로: (0,0) SR 로 NTP 를 끄면 다음 패킷부터 RTP 상대 시각으로 바뀌어 시각이 크게 튄다.
        // 연속 시계가 0 값 SR 을 경고와 함께 무시한다(국표 등 NTP 끄기 호출은 비연속 경로라 그대로).
        _ntp_stamp.setNtpStampContinuous(rtp_stamp, ntp_stamp_ms);
        return;
    }
    _disable_ntp = rtp_stamp == 0 && ntp_stamp_ms == 0;
    if (!_disable_ntp) {
        _ntp_stamp.setNtpStamp(rtp_stamp, ntp_stamp_ms);
    }
}

void RtpTrack::setPayloadType(uint8_t pt) {
    _pt = pt;
}

////////////////////////////////////////////////////////////////////////////////////

void RtpTrackImp::setOnSorted(OnSorted cb) {
    _on_sorted = std::move(cb);
}

void RtpTrackImp::setBeforeSorted(BeforeSorted cb) {
    _on_before_sorted = std::move(cb);
}

void RtpTrackImp::onRtpSorted(RtpPacket::Ptr rtp) {
    if (_on_sorted) {
        _on_sorted(std::move(rtp));
    }
}

void RtpTrackImp::onBeforeRtpSorted(const RtpPacket::Ptr &rtp) {
    if (_on_before_sorted) {
        _on_before_sorted(rtp);
    }
}

}//namespace mediakit
