/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "WebRtcPlayer.h"

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Util/base64.h"

#include <algorithm>
#include <chrono>
#include <mutex>

using namespace std;
using namespace toolkit;

namespace mediakit {

namespace Rtc {
#define RTC_FIELD "rtc."
const string kBfilter = RTC_FIELD "bfilter";
// EdgeFlow: 동시 시청자의 초기 키프레임이 한꺼번에 나가 손실·NACK 이 나는 것을 막는 송신 페이싱(0.50 64칸 실측: 키프레임 전 손실 7천 패킷).
//   키프레임 1장(8Mbps 원천 약 215패킷·250KB)을 시청자별 상한(paceViewerMbps)과 서버 전체 상한(paceTotalMbps)에 맞춰 시간차로 보낸다.
//   paceViewerMbps 또는 paceTotalMbps 가 0 이면 끈다. paceSuffix 가 비어 있으면 모든 스트림, 아니면 그 접미사 스트림(기본 ~key)만.
const string kPaceViewerMbps = RTC_FIELD "paceViewerMbps";
const string kPaceTotalMbps = RTC_FIELD "paceTotalMbps";
const string kPaceSuffix = RTC_FIELD "paceSuffix";
const string kPaceMinPackets = RTC_FIELD "paceMinPackets";
const string kPaceMaxDelayMs = RTC_FIELD "paceMaxDelayMs";
// 새 WHEP 세션을 요청 처리 스레드가 아니라 가장 한가한 poller 에 만든다(0 이면 기존처럼 현재 스레드 우선).
const string kBalancePoller = RTC_FIELD "balancePoller";
// 브라우저 키프레임 요청(RTCP PLI/FIR)에 그 시청자에게만 마지막 IDR 부터 GOP 캐시를 다시 보내 응답한다(1 켬, 0 이면 예전처럼 무시).
//   withsys 2026-12: 카메라↔서버 구간 흔들림으로 원본에 0.6~1.1초 공백 → 브라우저가 늦은 프레임을 버리고 다음 자연 IDR 까지 멈췄다.
const string kPliResend = RTC_FIELD "pliResend";
// 한 세션에서 PLI 응답(또는 재생 시작·교체 때 GOP 캐시 송출) 뒤 이 시간(ms) 안에 온 요청은 무시하고 센다(재전송 대역 상한).
//   하한 200ms(0 이하 포함). 실제 간격 = max(이 값, 직전 재전송 GOP 길이, 연속 응답 백오프 2배씩 최대 8초 — 10초 조용하면 되돌림).
const string kPliMinIntervalMs = RTC_FIELD "pliMinIntervalMs";
// 재전송할 GOP 캐시(영상) 크기 상한(KB). 넘으면 보내지 않고 센다(0 이하면 상한 없음).
//   2048KB = 8Mbps 원본의 2초 GOP. 재전송은 paceViewerMbps(40)로 페이싱하므로 상한이면 약 0.42초에 나가고, 페이싱 지연 상한
//   paceMaxDelayMs(600ms, 40Mbps 로 약 3MB) 안에 들어 꼬리가 한꺼번에 몰리지 않는다. 그보다 큰 GOP 는 자연 IDR 을 기다린다.
const string kPliResendMaxKB = RTC_FIELD "pliResendMaxKB";
static onceToken token([]() {
    mINI::Instance()[kBfilter] = 0;
    mINI::Instance()[kPaceViewerMbps] = 40;
    // 0.50 64칸 웹 실측(2026-11-25): 400Mbps 손실 15,882·첫 키프레임 3.28초, 200Mbps 손실 2,441·1.99초, 150Mbps 3,466·2.34초 → 200.
    //   남는 손실은 브라우저 하나가 연결 64개를 동시에 받는 수신 쪽 한계로 본다(16칸은 0.80초·손실 0).
    mINI::Instance()[kPaceTotalMbps] = 200;
    mINI::Instance()[kPaceSuffix] = "~key";
    mINI::Instance()[kPaceMinPackets] = 16;
    mINI::Instance()[kPaceMaxDelayMs] = 600;
    mINI::Instance()[kBalancePoller] = 1;
    mINI::Instance()[kPliResend] = 1;
    mINI::Instance()[kPliMinIntervalMs] = 1000;
    mINI::Instance()[kPliResendMaxKB] = 2048;
});
} // namespace Rtc

namespace {
uint64_t steadyNowUs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
// 서버 전체 송신 시각표(모든 시청자 공유): 다음에 보낼 수 있는 시각.
std::mutex g_pace_mtx;
uint64_t g_pace_next_us = 0;
} // namespace

H264BFrameFilter::H264BFrameFilter()
    : _last_seq(0)
    , _last_stamp(0)
    , _first_packet(true) {}

RtpPacket::Ptr H264BFrameFilter::processPacket(const RtpPacket::Ptr &packet) {
    if (!packet) {
        return nullptr;
    }

    if (isH264BFrame(packet)) {
        return nullptr;
    }

    auto cur_stamp = packet->getStamp();
    auto cur_seq = packet->getSeq();

    if (_first_packet) {
        _first_packet = false;
        _last_seq = cur_seq;
        _last_stamp = cur_stamp;
    }

    // 处理时间戳连续性问题
    if (cur_stamp < _last_stamp) {
        return nullptr;
    }
    _last_stamp = cur_stamp;

    // 处理 seq 连续性问题
    if (cur_seq > _last_seq + 4) {
        RtpHeader *header = packet->getHeader();
        _last_seq = (_last_seq + 1) & 0xFFFF;
        header->seq = htons(_last_seq);
    }

    return packet;
}

bool H264BFrameFilter::isH264BFrame(const RtpPacket::Ptr &packet) const {
    uint8_t *payload = packet->getPayload();
    size_t payload_size = packet->getPayloadSize();

    if (payload_size < 1) {
        return false;
    }

    uint8_t nal_unit_type = payload[0] & 0x1F;
    switch (nal_unit_type) {
        case 24: // STAP-A
            return handleStapA(payload, payload_size);
        case 28: // FU-A
            return handleFua(payload, payload_size);
        default:
            if (nal_unit_type < 24) {
                return isBFrameByNalType(nal_unit_type, payload + 1, payload_size - 1);
            }
            return false;
    }
}

bool H264BFrameFilter::handleStapA(const uint8_t *payload, size_t payload_size) const {
    size_t offset = 1;
    while (offset + 2 <= payload_size) {
        uint16_t nalu_size = (payload[offset] << 8) | payload[offset + 1];
        offset += 2;
        if (offset + nalu_size > payload_size || nalu_size < 1) {
            return false;
        }
        uint8_t original_nal_type = payload[offset] & 0x1F;
        if (original_nal_type < 24) {
            if (isBFrameByNalType(original_nal_type, payload + offset + 1, nalu_size - 1)) {
                return true;
            }
        }
        offset += nalu_size;
    }
    return false;
}

bool H264BFrameFilter::handleFua(const uint8_t *payload, size_t payload_size) const {
    if (payload_size < 2) {
        return false;
    }
    uint8_t fu_header = payload[1];
    uint8_t original_nal_type = fu_header & 0x1F;
    bool start_bit = fu_header & 0x80;
    if (start_bit) {
        return isBFrameByNalType(original_nal_type, payload + 2, payload_size - 2);
    }
    return false;
}

bool H264BFrameFilter::isBFrameByNalType(uint8_t nal_type, const uint8_t *data, size_t size) const {
    if (size < 1) {
        return false;
    }

    if (nal_type != NAL_NIDR && nal_type != NAL_PARTITION_A && nal_type != NAL_PARTITION_B && nal_type != NAL_PARTITION_C) {
        return false;
    }

    uint8_t slice_type = extractSliceType(data, size);
    return slice_type == H264SliceTypeB || slice_type == H264SliceTypeB1;
}

int H264BFrameFilter::decodeExpGolomb(const uint8_t *data, size_t size, size_t &bitPos) const {
    if (bitPos >= size * 8)
        return -1;

    int leadingZeroBits = 0;
    while (bitPos < size * 8 && !getBit(data, bitPos++)) {
        leadingZeroBits++;
    }

    int result = (1 << leadingZeroBits) - 1;
    for (int i = 0; i < leadingZeroBits; i++) {
        if (bitPos < size * 8) {
            result += getBit(data, bitPos++) << (leadingZeroBits - i - 1);
        }
    }

    return result;
}

int H264BFrameFilter::getBit(const uint8_t *data, size_t pos) const {
    size_t byteIndex = pos / 8;
    size_t bitOffset = pos % 8;
    uint8_t byte = data[byteIndex];
    return (byte >> (7 - bitOffset)) & 0x01;
}

uint8_t H264BFrameFilter::extractSliceType(const uint8_t *data, size_t size) const {
    size_t bitPos = 0;
    int first_mb_in_slice = decodeExpGolomb(data, size, bitPos);
    int slice_type = decodeExpGolomb(data, size, bitPos);

    if (slice_type >= 0 && slice_type <= 9) {
        return static_cast<uint8_t>(slice_type);
    }
    return -1;
}

WebRtcPlayer::Ptr WebRtcPlayer::create(const EventPoller::Ptr &poller,
                                       const RtspMediaSource::Ptr &src,
                                       const MediaInfo &info,
                                       WebRtcTransport::Role role,
                                       WebRtcTransport::SignalingProtocols signaling_protocols) {
    WebRtcPlayer::Ptr ret(new WebRtcPlayer(poller, src, info), [](WebRtcPlayer *ptr) {
        ptr->onDestory();
        delete ptr;
    });
    ret->setRole(role);
    ret->setSignalingProtocols(signaling_protocols);
    ret->onCreate();
    return ret;
}

WebRtcPlayer::WebRtcPlayer(const EventPoller::Ptr &poller,
                           const RtspMediaSource::Ptr &src,
                           const MediaInfo &info) : WebRtcTransportImp(poller) {
    _media_info = info;
    _play_src = src;
    CHECK(src);

    GET_CONFIG(bool, direct_proxy, Rtsp::kDirectProxy);
    _send_config_frames_once = direct_proxy;

    GET_CONFIG(bool, enable, Rtc::kBfilter);
    _bfliter_flag = enable;
    _is_h264 = false;
    _bfilter = std::make_shared<H264BFrameFilter>();
}

void WebRtcPlayer::onStartWebRTC() {
    auto playSrc = _play_src.lock();
    if (!playSrc) {
        onShutdown(SockException(Err_shutdown, "rtsp media source was shutdown"));
        return;
    }
    WebRtcTransportImp::onStartWebRTC();
    attachReader(playSrc);
}

// EdgeFlow: 최초 재생과 세션 유지 교체(switchSource)가 공유하는 독자 연결
void WebRtcPlayer::attachReader(const RtspMediaSource::Ptr &playSrc) {
    for (auto &name : _codec_by_type) {
        name.clear();
    }
    for (auto &track : playSrc->getTracks(true)) {
        auto type = track->getTrackType();
        if (type == TrackVideo || type == TrackAudio) {
            _codec_by_type[type] = track->getCodecName();
        }
    }
    {
        GET_CONFIG(float, viewer_mbps, Rtc::kPaceViewerMbps);
        GET_CONFIG(float, total_mbps, Rtc::kPaceTotalMbps);
        GET_CONFIG(string, suffix, Rtc::kPaceSuffix);
        const auto &stream = playSrc->getMediaTuple().stream;
        _pace_enabled = viewer_mbps > 0 && total_mbps > 0
            && (suffix.empty() || (stream.size() >= suffix.size() && stream.compare(stream.size() - suffix.size(), suffix.size(), suffix) == 0));
        _pace_next_us = 0;
    }
    if (canSendRtp()) {
        playSrc->pause(false);
        _reader = playSrc->getRing()->attach(getPoller(), true);
        weak_ptr<WebRtcPlayer> weak_self = static_pointer_cast<WebRtcPlayer>(shared_from_this());
        weak_ptr<Session> weak_session = static_pointer_cast<Session>(getSession());
        _reader->setGetInfoCB([weak_session]() {
            Any ret;
            ret.set(static_pointer_cast<Session>(weak_session.lock()));
            return ret;
        });
        _reader->setReadCB2([weak_self](const RtspMediaSource::RingDataType &pkt, bool is_key) {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }
            auto &pass = strong_self->_gop_pass;
            if (pass.active()) {
                // PLI 응답 재전송 패스(resendGopCache 의 flushGop 동기 호출): 측정 또는 영상만 재작성·강제 페이싱 송출.
                std::vector<RtpPacket::Ptr> out;
                pass.onCacheItem(*pkt, is_key, strong_self->_cont[TrackVideo], out);
                strong_self->sendBatch(std::move(out), true);
                return;
            }

            if (strong_self->_send_config_frames_once && !pkt->empty()) {
                const auto &first_rtp = pkt->front();
                strong_self->sendConfigFrames(first_rtp);
                strong_self->_send_config_frames_once = false;
            }

            std::vector<RtpPacket::Ptr> out;
            out.reserve(pkt->size());
            pkt->for_each([&](const RtpPacket::Ptr &rtp) {
                if (strong_self->_bfliter_flag && TrackVideo == rtp->type && strong_self->_is_h264) {
                    auto rtp_filter = strong_self->_bfilter->processPacket(rtp);
                    if (rtp_filter) {
                        out.emplace_back(strong_self->rewriteForContinuity(rtp_filter));
                    }
                } else {
                    out.emplace_back(strong_self->rewriteForContinuity(rtp));
                }
            });
            strong_self->sendBatch(std::move(out));
        });
        // 독자를 붙이며 GOP 캐시를 이미 보냈다 — 직후 브라우저 PLI 에 같은 GOP 를 다시 보내지 않게 간격 기준으로 삼는다.
        _kf_gate.markAttached(getCurrentMillisecond());
        _reader->setDetachCB([weak_self]() {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }
            strong_self->onShutdown(SockException(Err_shutdown, "rtsp ring buffer detached"));
        });

        _reader->setMessageCB([weak_self](const toolkit::Any &data) {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }
            if (data.is<Buffer>()) {
                auto &buffer = data.get<Buffer>();
                // PPID 51: 文本string  [AUTO-TRANSLATED:69a8cf81]
                // PPID 51: Text string
                // PPID 53: 二进制  [AUTO-TRANSLATED:faf00c3e]
                // PPID 53: Binary
                strong_self->sendDatachannel(0, 51, buffer.data(), buffer.size());
            } else {
                WarnL << "Send unknown message type to webrtc player: " << data.type_name();
            }
        });
    }
}

void WebRtcPlayer::sendBatch(std::vector<RtpPacket::Ptr> &&out, bool force_pace) {
    if (out.empty()) {
        return;
    }
    const uint64_t now = steadyNowUs();
    GET_CONFIG(uint32_t, min_packets, Rtc::kPaceMinPackets);
    GET_CONFIG(float, viewer_mbps, Rtc::kPaceViewerMbps);
    GET_CONFIG(float, total_mbps, Rtc::kPaceTotalMbps);
    GET_CONFIG(uint32_t, max_delay_ms, Rtc::kPaceMaxDelayMs);
    // 페이싱 대상: 접미사 대상 스트림(_pace_enabled), 또는 PLI 재전송 묶음(force_pace — 접미사와 무관, 시청자별 속도 paceViewerMbps 재사용).
    const bool pace = _pace_enabled || (force_pace && viewer_mbps > 0);
    // 앞서 시간차로 예약한 묶음이 아직 남아 있으면 이 묶음(라이브 포함)도 즉시 보내지 않고 그 뒤에 줄 세운다(seq 순서 유지).
    const bool queued = !_pace_queue.empty();
    // 큰 묶음(키프레임)이거나, 앞서 페이싱한 패킷이 아직 나가는 중이면(순서 유지) 페이싱한다.
    if (!queued && (!pace || (out.size() < min_packets && _pace_next_us <= now))) {
        for (size_t i = 0; i < out.size(); ++i) {
            onSendRtp(out[i], i + 1 == out.size());
        }
        return;
    }
    const uint64_t max_delay_us = (uint64_t)max_delay_ms * 1000;

    // 패킷별 송신 시각을 정한다(시청자별·서버 전체 시각표 중 늦은 쪽). 1 Mbit/s = 1 bit/µs.
    std::vector<uint64_t> at_us(out.size());
    if (pace) {
        std::lock_guard<std::mutex> lck(g_pace_mtx);
        auto viewer_next = (std::max)(_pace_next_us, now);
        for (size_t i = 0; i < out.size(); ++i) {
            const double bits = (double)out[i]->size() * 8.0;
            auto global_at = now;
            if (total_mbps > 0) {
                // 서버 전체: 누수 버킷(속도 상한만큼 시각표가 전진, 시청자별 시각표와 독립). 밀린 양은 max_delay 로 제한한다.
                global_at = (std::max)(g_pace_next_us, now);
                g_pace_next_us = (std::min)(global_at + (uint64_t)(bits / total_mbps), now + max_delay_us);
            }
            auto at = (std::max)(viewer_next, global_at);
            if (at - now > max_delay_us) {
                at = now + max_delay_us;
            }
            viewer_next = at + (uint64_t)(bits / viewer_mbps);
            at_us[i] = at;
        }
        _pace_next_us = viewer_next;
    } else {
        // 페이싱 대상이 아닌 라이브인데 재전송 묶음이 아직 나가는 중 — 속도 제한 없이 대기열 끝에 붙인다.
        std::fill(at_us.begin(), at_us.end(), (std::max)(now, _pace_queue.lastDue()));
    }

    // 같은 지연(ms, 올림)의 패킷을 한 묶음으로 대기열에 넣는다. 예약 작업은 「자기 예정 시각 이하의 앞 묶음」을 순서대로 꺼내
    // 보내므로, 작업이 늦게·뒤바뀌어 불려도 패킷 순서가 유지된다(PacedSendQueue).
    weak_ptr<WebRtcPlayer> weak_self = static_pointer_cast<WebRtcPlayer>(shared_from_this());
    auto delayOf = [now](uint64_t at) { return at > now ? (at - now + 999) / 1000 : (uint64_t)0; };
    size_t begin = 0;
    while (begin < out.size()) {
        const uint64_t delay = delayOf(at_us[begin]);
        size_t end = begin + 1;
        while (end < out.size() && delayOf(at_us[end]) == delay) {
            ++end;
        }
        std::vector<RtpPacket::Ptr> group(std::make_move_iterator(out.begin() + begin), std::make_move_iterator(out.begin() + end));
        if (delay == 0 && _pace_queue.empty()) {
            for (size_t i = 0; i < group.size(); ++i) {
                onSendRtp(group[i], i + 1 == group.size());
            }
        } else {
            const uint64_t due = _pace_queue.push(now + delay * 1000, std::move(group));
            getPoller()->doDelayTask(delayOf(due), [weak_self, due]() {
                if (auto self = weak_self.lock()) {
                    self->_pace_queue.drain(due, [&](std::vector<RtpPacket::Ptr> &packets) {
                        for (size_t i = 0; i < packets.size(); ++i) {
                            self->onSendRtp(packets[i], i + 1 == packets.size());
                        }
                    });
                }
                return (uint64_t)0;
            });
        }
        begin = end;
    }
}

bool WebRtcPlayer::switchSource(const RtspMediaSource::Ptr &src, std::string &err) {
    if (!src) {
        err = "source is null";
        return false;
    }
    auto cur = _play_src.lock();
    if (cur && cur.get() == src.get()) {
        return true; // 같은 소스 — 할 일 없음
    }
    if (!canSendRtp()) {
        err = "session cannot send rtp";
        return false;
    }
    // 코덱 일치 검사 — 세션의 SDP 는 재협상하지 않으므로 타입별 코덱이 같아야 한다(해상도·프로파일은 in-band SPS 로 처리된다)
    for (auto &track : src->getTracks(true)) {
        auto type = track->getTrackType();
        if (type != TrackVideo && type != TrackAudio) {
            continue;
        }
        auto &negotiated = _codec_by_type[type];
        if (!negotiated.empty() && strcasecmp(negotiated.c_str(), track->getCodecName()) != 0) {
            err = std::string("codec mismatch: session ") + negotiated + " vs stream " + track->getCodecName();
            return false;
        }
    }
    auto old_url = cur ? cur->getUrl() : std::string("(expired)");
    if (_reader) {
        _reader->setDetachCB(nullptr); // 독자 교체는 종료가 아니다
        _reader = nullptr;
    }
    for (auto &st : _cont) {
        st.markSwitch();
    }
    _bfilter = std::make_shared<H264BFrameFilter>();
    _is_h264 = false;
    for (auto &track : src->getTracks(true)) {
        if (track->getTrackType() == TrackVideo) {
            _is_h264 = track->getCodecId() == CodecH264;
        }
    }
    _play_src = src;
    auto &tuple = src->getMediaTuple();
    _media_info.vhost = tuple.vhost;
    _media_info.app = tuple.app;
    _media_info.stream = tuple.stream;
    ++_switch_count;
    attachReader(src);
    InfoL << "whep session switched(" << _switch_count << "): " << old_url << " -> " << src->getUrl();
    return true;
}

RtpPacket::Ptr WebRtcPlayer::rewriteForContinuity(const RtpPacket::Ptr &rtp) {
    if (rtp->type != TrackVideo && rtp->type != TrackAudio) {
        return rtp;
    }
    // 교체(이어 붙이기)·PLI 재전송(seq 이어 가기·timestamp 를 마지막 송출 바로 뒤로) 규칙은 WebRtcPlayerContinuity.h
    return _cont[rtp->type].rewrite(rtp);
}

void WebRtcPlayer::onRecvKeyFrameRequest(PSFBType fmt) {
    GET_CONFIG(bool, enable, Rtc::kPliResend);
    GET_CONFIG(int, min_interval_ms, Rtc::kPliMinIntervalMs);
    const auto now = getCurrentMillisecond();
    if (!enable) {
        ++_kf_gate.received;
        ++_kf_gate.skipped;
        return;
    }
    if (!_kf_gate.onRequest(now, min_interval_ms)) {
        return; // 필요한 간격 안 — 세션 종료 요약에만 센다(요청마다 로그를 남기지 않는다)
    }
    uint64_t gop_ms = 0, gop_bytes = 0;
    switch (resendGopCache(gop_ms, gop_bytes)) {
    case GopResendDecision::kSend:
        _kf_gate.markAnswered(now, min_interval_ms, gop_ms);
        DebugL << "whep " << (fmt == PSFBType::RTCP_PSFB_FIR ? "FIR" : "PLI") << " 응답: GOP 캐시 재전송(" << _media_info.shortUrl() << ") "
               << gop_bytes / 1024 << "KB·" << gop_ms << "ms, 다음 간격 " << _kf_gate.requiredInterval(min_interval_ms) << "ms, 누적 응답 "
               << _kf_gate.answered;
        break;
    case GopResendDecision::kOversize:
        ++_kf_gate.oversize;
        break;
    default:
        ++_kf_gate.skipped;
        break;
    }
}

GopResendDecision WebRtcPlayer::resendGopCache(uint64_t &gop_ms, uint64_t &gop_bytes) {
    if (!_reader || !canSendRtp()) {
        return GopResendDecision::kNoCache;
    }
    if (_bfliter_flag) {
        // B프레임 필터(rtc.bfilter=1)는 재전송하지 않는다: H264BFrameFilter::processPacket 이 공유 링 패킷의 seq 를 제자리에서
        // 고치는 기존 결함이 있어, 캐시를 필터에 다시 통과시키면 다른 시청자가 받을 공유 캐시의 seq 를 더 어지럽힌다.
        return GopResendDecision::kNoCache;
    }
    if (!_cont[TrackVideo].hasLast()) {
        return GopResendDecision::kNoCache; // 아직 보낸 영상이 없다 — 이을 기준이 없다
    }
    // 1) 측정: 이 독자의 링 저장소(같은 poller 의 분배기 사본 = 이 시청자가 받은 것과 같은 상태)를 동기로 훑어 크기·길이를 잰다.
    _gop_pass.begin(GopResendPass::kMeasure);
    _reader->flushGop();
    _gop_pass.end();
    GET_CONFIG(int, max_kb, Rtc::kPliResendMaxKB);
    auto decision = decideGopResend(_gop_pass, max_kb);
    gop_ms = _gop_pass.durationMs();
    gop_bytes = _gop_pass.bytes;
    if (decision != GopResendDecision::kSend) {
        return decision;
    }
    // 2) 송출: 같은 캐시를 영상만 seq·timestamp 를 이어 재작성하고 강제 페이싱으로 보낸다. 동기 호출이라 라이브 패킷과 섞이지 않는다.
    auto &st = _cont[TrackVideo];
    if (!st.beginResend()) {
        return GopResendDecision::kNoCache; // 교체 직후(새 소스 첫 패킷 전)
    }
    _gop_pass.begin(GopResendPass::kSend);
    _reader->flushGop();
    _gop_pass.end();
    return st.endResend() ? GopResendDecision::kSend : GopResendDecision::kNoCache;
}

void WebRtcPlayer::onDestory() {
    auto duration = getDuration();
    auto bytes_usage = getBytesUsage();
    // 流量统计事件广播  [AUTO-TRANSLATED:6b0b1234]
    // Traffic statistics event broadcast
    GET_CONFIG(uint32_t, iFlowThreshold, General::kFlowThreshold);
    if (_kf_gate.received) {
        // EdgeFlow: 키프레임 요청 응답 세션 요약 한 줄(요청마다 남기지 않는다)
        InfoL << "whep 키프레임 요청 요약(" << _media_info.shortUrl() << "): 수신 " << _kf_gate.received << "·응답 " << _kf_gate.answered
              << "·간격 안 무시 " << _kf_gate.throttled << "·보낼 것 없음 " << _kf_gate.skipped << "·크기 상한 초과 " << _kf_gate.oversize
              << "·재전송 패킷 "
              << _cont[TrackVideo].resentPackets() << "·시청 " << duration << "초";
    }
    if (_reader && getSession()) {
        WarnL << "RTC播放器(" << _media_info.shortUrl() << ")结束播放,耗时(s):" << duration;
        if (bytes_usage >= iFlowThreshold * 1024) {
            NOTICE_EMIT(BroadcastFlowReportArgs, Broadcast::kBroadcastFlowReport, _media_info, bytes_usage, duration, true, *getSession());
        }
    }
    WebRtcTransportImp::onDestory();
}

void WebRtcPlayer::onRtcConfigure(RtcConfigure &configure) const {
    auto playSrc = _play_src.lock();
    if (!playSrc) {
        return;
    }
    WebRtcTransportImp::onRtcConfigure(configure);
    // 这是播放  [AUTO-TRANSLATED:d93c019e]
    // This is playing
    configure.audio.direction = configure.video.direction = RtpDirection::sendonly;
    configure.setPlayRtspInfo(playSrc->getSdp());
}

void WebRtcPlayer::sendConfigFrames(const RtpPacket::Ptr &packet) {
    auto play_src = _play_src.lock();
    if (!play_src) {
        return;
    }
    SdpParser parser(play_src->getSdp());
    auto video_sdp = parser.getTrack(TrackVideo);
    if (!video_sdp) {
        return;
    }
    auto video_track = dynamic_pointer_cast<VideoTrack>(Factory::getTrackBySdp(video_sdp));
    if (!video_track) {
        return;
    }
    _is_h264 = video_track->getCodecId() == CodecH264;
    auto frames = video_track->getConfigFrames();
    if (frames.empty()) {
        return;
    }
    auto encoder = mediakit::Factory::getRtpEncoderByCodecId(video_track->getCodecId(), 0);
    if (!encoder) {
        return;
    }

    GET_CONFIG(uint32_t, video_mtu, Rtp::kVideoMtuSize);
    encoder->setRtpInfo(packet->getSSRC(), video_mtu, packet->sample_rate, packet->getHeader()->pt, packet->data()[1], packet->track_index);

    auto seq = packet->getSeq() - frames.size();
    for (const auto &frame : frames) {
        auto rtp = encoder->getRtpInfo().makeRtp(TrackVideo, frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize(), false, 0);
        auto header = rtp->getHeader();
        header->seq = htons(seq++);
        header->stamp = htonl(packet->getStamp());
        rtp->ntp_stamp = packet->getStampMS(true);
        onSendRtp(rtp, false);
    }
}

}// namespace mediakit