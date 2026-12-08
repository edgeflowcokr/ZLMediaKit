/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTCPLAYER_H
#define ZLMEDIAKIT_WEBRTCPLAYER_H

#include "WebRtcTransport.h"
#include "Rtsp/RtspMediaSource.h"
#include "WebRtcPlayerContinuity.h"

namespace mediakit {
/**
 * @brief H.264 B 帧过滤器
 * 用于从 H.264 RTP 流中移除 B 帧
 */
class H264BFrameFilter {
public:
    /**
     * ISO_IEC_14496-10-AVC-2012
     * Table 7-6 – Name association to slice_type
     */
    enum H264SliceType {
        H264SliceTypeP = 0,
        H264SliceTypeB = 1,
        H264SliceTypeI = 2,
        H264SliceTypeSP = 3,
        H264SliceTypeSI = 4,
        H264SliceTypeP1 = 5,
        H264SliceTypeB1 = 6,
        H264SliceTypeI1 = 7,
        H264SliceTypeSP1 = 8,
        H264SliceTypeSI1 = 9,
    };

    enum H264NALUType {
        NAL_NIDR = 1,
        NAL_PARTITION_A = 2,
        NAL_PARTITION_B = 3,
        NAL_PARTITION_C = 4,
        NAL_IDR = 5,
    };

    H264BFrameFilter();

    ~H264BFrameFilter() = default;

    /**
     * @brief 处理单个 RTP 包，移除 B 帧
     * @param packet 输入的 RTP 包
     * @return 如果不是 B 帧则返回原包，否则返回 nullptr
     */
    RtpPacket::Ptr processPacket(const RtpPacket::Ptr &packet);

private:
    /**
     * @brief 判断 RTP 包是否包含 H.264 的 B 帧
     * @param packet RTP 包
     * @return 如果是 B 帧返回 true，否则返回 false
     */
    bool isH264BFrame(const RtpPacket::Ptr &packet) const;

    /**
     * @brief 根据 NAL 类型和数据判断是否是 B 帧
     * @param nal_type NAL 单元类型
     * @param data NAL 单元数据（不含 NAL 头）
     * @param size 数据大小
     * @return 如果是 B 帧返回 true，否则返回 false
     */
    bool isBFrameByNalType(uint8_t nal_type, const uint8_t *data, size_t size) const;

    /**
     * @brief 解析指数哥伦布编码
     * @param data 数据缓冲区
     * @param size 缓冲区大小
     * @param bits_offset 位偏移量
     * @return 解析出的数值
     */
    int decodeExpGolomb(const uint8_t *data, size_t size, size_t &bitPos) const;

    /**
     * @brief 从比特流中读取位
     * @param data 数据缓冲区
     * @param size 缓冲区大小
     * @return 读取的位值（0 或 1）
     */
    int getBit(const uint8_t *data, size_t size) const;

    /**
     * @brief 提取切片类型值
     * @param data 数据缓冲区
     * @param size 缓冲区大小
     * @return 切片类型值
     */
    uint8_t extractSliceType(const uint8_t *data, size_t size) const;

    /**
     * @brief 处理FU-A分片
     * @param payload 数据缓冲区
     * @param payload_size 缓冲区大小
     * @return 如果是 B 帧返回 true，否则返回 false
     */
    bool handleFua(const uint8_t *payload, size_t payload_size) const;

    /**
   * @brief 处理 STAP-A 组合包
   * @param payload 数据缓冲区
   * @param payload_size 缓冲区大小
   * @return 如果是 B 帧返回 true，否则返回 false
   */
    bool handleStapA(const uint8_t *payload, size_t payload_size) const;


private:
    uint16_t _last_seq; // 维护输出流的序列号
    uint32_t _last_stamp; // 维护输出流的时间戳
    bool _first_packet; // 是否是第一个包的标记
};

namespace Rtc {
// EdgeFlow: 새 시청자 초기 키프레임 송신 페이싱·세션 poller 분산 설정(WebRtcPlayer.cpp 정의)
extern const std::string kBalancePoller;
}

class WebRtcPlayer : public WebRtcTransportImp {
public:
    using Ptr = std::shared_ptr<WebRtcPlayer>;
    static Ptr create(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src, const MediaInfo &info,
                      WebRtcTransport::Role role, WebRtcTransport::SignalingProtocols signaling_protocols);
    MediaInfo getMediaInfo() { return _media_info; }

    /**
     * EdgeFlow: 세션 유지 스트림 교체 — PeerConnection·DTLS·SRTP 는 그대로 두고 송출 소스(RtspMediaSource)만 바꾼다.
     * 새 소스의 RTP 는 seq·timestamp 를 이전 스트림에 이어 붙여 브라우저가 같은 스트림으로 받게 한다.
     * 소유 poller 스레드에서 호출할 것. 코덱이 협상된 것과 다르면 false 와 err.
     * docs/LIVE_FAST_CHANNEL_SWITCH_DESIGN.md §4.3
     */
    bool switchSource(const RtspMediaSource::Ptr &src, std::string &err);

protected:
    ///////WebRtcTransportImp override///////
    void onStartWebRTC() override;
    void onDestory() override;
    void onRtcConfigure(RtcConfigure &configure) const override;

private:
    WebRtcPlayer(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src, const MediaInfo &info);

    void sendConfigFrames(const RtpPacket::Ptr &packet);
    // EdgeFlow: 소스 링버퍼에 독자를 붙인다(최초 재생·교체 공용)
    void attachReader(const RtspMediaSource::Ptr &playSrc);
    // EdgeFlow: 교체 뒤 새 소스의 RTP seq·timestamp 를 이전 스트림에 이어 붙인다(필요할 때만 복사본을 만든다)
    RtpPacket::Ptr rewriteForContinuity(const RtpPacket::Ptr &rtp);
    // EdgeFlow: 한 묶음(보통 한 프레임)의 RTP 를 보낸다. 페이싱 대상이면 시청자별·서버 전체 속도 상한에 맞춰 시간차를 둔다.
    //   force_pace: PLI 재전송 묶음 — 접미사와 무관하게 시청자별 속도(paceViewerMbps)로 페이싱한다.
    //   앞서 시간차로 예약한 묶음이 남아 있으면 어떤 묶음이든 그 뒤에 줄 세운다(_pace_queue, seq 순서 유지).
    void sendBatch(std::vector<RtpPacket::Ptr> &&out, bool force_pace = false);
    // EdgeFlow: 브라우저 PLI/FIR 응답 — 이 시청자에게만 마지막 IDR 부터 GOP 캐시(영상)를 seq·timestamp 를 이어 다시 보낸다.
    void onRecvKeyFrameRequest(PSFBType fmt) override;
    // EdgeFlow: GOP 캐시 재전송 본체(측정 → 크기 상한 판단 → 송출). gop_ms·gop_bytes 는 측정한 캐시 길이·크기.
    GopResendDecision resendGopCache(uint64_t &gop_ms, uint64_t &gop_bytes);

private:
    // 媒体相关元数据  [AUTO-TRANSLATED:f4cf8045]
    // Media related metadata
    MediaInfo _media_info;
    // 播放的rtsp源  [AUTO-TRANSLATED:9963eed1]
    // Playing rtsp source
    std::weak_ptr<RtspMediaSource> _play_src;

    // rtp 直接转发情况下通常会缺少 sps/pps, 在转发 rtp 前, 先发送一次相关帧信息, 部分情况下是可以播放的  [AUTO-TRANSLATED:65fdf16a]
    // In the case of direct RTP forwarding, sps/pps is usually missing. Before forwarding RTP, send the relevant frame information once. In some cases, it can be played.
    bool _send_config_frames_once { false };

    // 播放rtsp源的reader对象  [AUTO-TRANSLATED:7b305055]
    // Reader object for playing rtsp source
    RtspMediaSource::RingType::RingReader::Ptr _reader;

    bool _is_h264 { false };
    bool _bfliter_flag { false };
    bool _pace_enabled { false };      // 이 시청자의 소스가 페이싱 대상인가(rtc.paceSuffix)
    uint64_t _pace_next_us { 0 };      // 이 시청자가 다음에 보낼 수 있는 시각(steady_clock µs)
    std::shared_ptr<H264BFrameFilter> _bfilter;

    // EdgeFlow: 트랙 타입별(0=video,1=audio) 송출 연속성 상태(교체·PLI 재전송의 seq/timestamp 재작성, WebRtcPlayerContinuity.h)
    RtpContinuity _cont[2];
    // EdgeFlow: 브라우저 키프레임 요청(PLI/FIR) 응답 간격 제한·집계(세션 종료 때 한 줄 요약)
    KeyFrameRequestGate _kf_gate;
    // EdgeFlow: GOP 캐시 재전송 패스(측정·송출) — 독자 콜백이 이 패스 중이면 음성을 건너뛰고, 첫 묶음이 키프레임이 아니면 아무것도 하지 않는다
    GopResendPass _gop_pass;
    // EdgeFlow: 시간차로 예약한 송출 묶음(순서 보장 대기열)
    PacedSendQueue _pace_queue;
    // 교체 시 코덱 일치 검사용 — 현재 소스의 트랙 타입별 코덱 이름(협상된 코덱과 같다)
    std::string _codec_by_type[2];
    uint32_t _switch_count { 0 };
};

}// namespace mediakit
#endif // ZLMEDIAKIT_WEBRTCPLAYER_H
