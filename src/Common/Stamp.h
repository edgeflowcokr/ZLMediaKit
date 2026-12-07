/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_STAMP_H
#define ZLMEDIAKIT_STAMP_H

#include <set>
#include <string>
#include <cstdint>
#include "Util/TimeTicker.h"

namespace mediakit {

class DeltaStamp {
public:
    DeltaStamp();
    virtual ~DeltaStamp() = default;

    /**
     * 计算时间戳增量
     * @param stamp 绝对时间戳
     * @param enable_rollback 是否允许相当时间戳回退
     * @return 时间戳增量
     * Calculate the timestamp increment
     * @param stamp Absolute timestamp
     * @param enable_rollback Whether to allow the timestamp to roll back
     * @return Timestamp increment
     
     * [AUTO-TRANSLATED:e8d21dcd]
     */
    int64_t deltaStamp(int64_t stamp, bool enable_rollback = true);
    int64_t relativeStamp(int64_t stamp, bool enable_rollback = true);
    int64_t relativeStamp();

    // 设置最大允许回退或跳跃幅度  [AUTO-TRANSLATED:e5b44ede]
    // Set the maximum allowed rollback or jump amplitude
    void setMaxDelta(size_t max_delta);

    // 重置
    void reset();

protected:
    virtual void needSync() {}

protected:
    int _max_delta;
    int _last_delta = 1;
    int64_t _last_stamp = 0;
    int64_t _relative_stamp = 0;
};

// 该类解决时间戳回环、回退问题  [AUTO-TRANSLATED:b442692c]
// This class solves the problem of timestamp loopback and rollback
// 计算相对时间戳或者产生平滑时间戳  [AUTO-TRANSLATED:0deabd6e]
// Calculate the relative timestamp or generate a smooth timestamp
class Stamp : public DeltaStamp{
public:
    Stamp();

    /**
     * 求取相对时间戳,同时实现了音视频同步、限制dts回退等功能
     * @param dts 输入dts，如果为0则根据系统时间戳生成
     * @param pts 输入pts，如果为0则等于dts
     * @param dts_out 输出dts
     * @param pts_out 输出pts
     * @param modifyStamp 是否用系统时间戳覆盖
     * Get the relative timestamp, which also implements audio and video synchronization, limits dts rollback, etc.
     * @param dts Input dts, if it is 0, it will be generated according to the system timestamp
     * @param pts Input pts, if it is 0, it is equal to dts
     * @param dts_out Output dts
     * @param pts_out Output pts
     * @param modifyStamp Whether to overwrite with the system timestamp
     
     * [AUTO-TRANSLATED:0b939dc5]
     */
    void revise(int64_t dts, int64_t pts, int64_t &dts_out, int64_t &pts_out,bool modifyStamp = false);

    /**
     * 再设置相对时间戳，用于seek用
     * @param relativeStamp 相对时间戳
     * Set the relative timestamp again, used for seek
     * @param relativeStamp Relative timestamp
     
     * [AUTO-TRANSLATED:fc087399]
     */
    void setRelativeStamp(int64_t relativeStamp);

    /**
     * 获取当前相对时间戳
     * @return
     * Get the current relative timestamp
     * @return
     
     * [AUTO-TRANSLATED:7ca29fde]
     */
    int64_t getRelativeStamp() const ;

    /**
     * 设置是否为回放模式，回放模式运行时间戳回退
     * @param playback 是否为回放模式
     * Set whether it is playback mode, playback mode allows timestamp rollback
     * @param playback Whether it is playback mode
     
     * [AUTO-TRANSLATED:ffe5e40b]
     */
    void setPlayBack(bool playback = true);

    /**
     * 音视频同步用，音频应该同步于视频(只修改音频时间戳)
     * 因为音频时间戳修改后不影响播放速度
     * Used for audio and video synchronization, audio should be synchronized with video (only modify audio timestamp)
     * Because modifying the audio timestamp does not affect the playback speed
     
     * [AUTO-TRANSLATED:7ac41a76]
     */
    void syncTo(Stamp &other, int count = 1);

    /**
     * 是否允许时间戳回退
     * Whether to allow timestamp rollback
     
     * [AUTO-TRANSLATED:1d32f7e3]
     */
    void enableRollback(bool flag);

    /**
     * 重置
     */
    void reset();

private:
    // 主要实现音视频时间戳同步功能  [AUTO-TRANSLATED:45863fce]
    // Mainly implements audio and video timestamp synchronization function
    void revise_l(int64_t dts, int64_t pts, int64_t &dts_out, int64_t &pts_out,bool modifyStamp = false);

    // 主要实现获取相对时间戳功能  [AUTO-TRANSLATED:4e042942]
    // Mainly implements the function of obtaining the relative timestamp
    void revise_l2(int64_t dts, int64_t pts, int64_t &dts_out, int64_t &pts_out,bool modifyStamp = false);

    void needSync() override;

private:
    bool _playback = false;
    int _need_sync = 0;
    // 默认不允许时间戳回滚  [AUTO-TRANSLATED:0163ff03]
    // Default does not allow timestamp rollback
    bool _enable_rollback = false;
    int64_t _relative_stamp = 0;
    int64_t _last_dts_in = 0;
    int64_t _last_dts_out = 0;
    int64_t _last_pts_out = 0;
    toolkit::SmoothTicker _ticker;
    Stamp *_sync_master = nullptr;
};

// dts生成器，  [AUTO-TRANSLATED:d8a794a2]
// dts generator,
// pts排序后就是dts  [AUTO-TRANSLATED:439ac368]
// pts after sorting is dts
class DtsGenerator{
public:
    bool getDts(uint64_t pts, uint64_t &dts);

private:
    bool getDts_l(uint64_t pts, uint64_t &dts);

private:
    uint64_t _dts_pts_offset = 0;
    uint64_t _last_dts = 0;
    uint64_t _last_pts = 0;
    uint64_t _last_max_pts = 0;
    size_t _frames_since_last_max_pts = 0;
    size_t _sorter_max_size = 0;
    size_t _count_sorter_max_size = 0;
    size_t _dts_restart_count = 0; // 생성기 수명 동안 재판정을 최대 8회로 제한한다.
    bool _dts_restart_limit_warned = false;
    // 지금까지 본 최대 PTS(불연속 판정 전용). _last_max_pts 는 B프레임 판정이 끝나면 더 갱신되지 않는다.
    uint64_t _max_pts_seen = 0;
    // 3초 넘는 PTS 역행(시간축 불연속)으로 판정을 처음부터 다시 한 횟수. 초기화 뒤에도 남겨 경고를 줄인다.
    size_t _discontinuity_count = 0;
    std::set<uint64_t> _pts_sorter;
};

// 한 출처(RTSP 세션)의 트랙들이 같은 시계 영역을 쓰게 하는 공유 상태(라이브 연속 경로).
// shift_us = 패킷 시계 - 이 서버 시계(µs). 먼저 시각을 정한 트랙이 정하고 나머지 트랙이 따른다 —
// 첫 SR 이 트랙마다 첫 패킷 앞·뒤로 엇갈려 와도 음성·영상이 서로 다른 영역(예: 카메라 NTP vs 이 서버 시계)에 고정되지 않게 한다.
struct NtpClockDomain {
    bool known = false;
    int64_t shift_us = 0;
};

class NtpStamp {
public:
    void setNtpStamp(uint32_t rtp_stamp, uint64_t ntp_stamp_ms);
    // Established live RTSP clocks must not jump on coarse/inconsistent SRs.
    // The first anchor and the legacy/VOD entry point retain their semantics.
    void setNtpStampContinuous(uint32_t rtp_stamp, uint64_t ntp_stamp_ms);
    void resetContinuousAnchor();
    uint64_t getNtpStamp(uint32_t rtp_stamp, uint32_t sample_rate);
    // 경고 로그에 붙일 출처 이름(스트림·트랙). 자격 증명이 든 URL 은 넣지 않는다.
    void setLogTag(std::string tag) { _log_tag = std::move(tag); }
    // 같은 출처 트랙끼리 공유할 시계 영역(소유자는 RtpMultiReceiver). nullptr 이면 트랙 단독.
    void setClockDomain(NtpClockDomain *domain) { _domain = domain; }

private:
    void update(uint32_t rtp_stamp, uint64_t ntp_stamp_us);
    uint64_t getNtpStampUS(uint32_t rtp_stamp, uint32_t sample_rate);
    // 같은 출처의 시계 경고를 1분에 한 번으로 줄인다(그 사이 건수는 다음 경고에 붙는다).
    bool allowClockWarning(uint32_t &suppressed);

private:
    uint32_t _last_rtp_stamp = 0;
    uint64_t _last_ntp_stamp_us = 0;
    uint32_t _sample_rate = 0;
    uint64_t _last_sr_ntp_ms = 0;
    uint32_t _last_sr_rtp_stamp = 0;
    bool _continuous_anchor = false;
    // SR 전 첫 패킷부터 로컬 시계를 잠정 기준으로 시각을 내보내고 있다(아직 SR 기준 없음).
    bool _provisional_clock = false;
    // SR 의 NTP 를 패킷 시계 영역으로 옮기는 차(µs): 패킷 시계 = SR NTP - 이 값.
    // 카메라 시계가 로컬과 크게 다르거나 도중에 재설정돼도 패킷 시계를 튀기지 않고 RTP 진행을 따르게 한다.
    int64_t _sr_offset_us = 0;
    int64_t _pending_phase_us = 0;
    uint32_t _slew_remainder = 0;
    bool _phase_warning_emitted = false;
    uint64_t _last_clock_warning_ms = 0;
    uint32_t _suppressed_clock_warnings = 0;
    std::string _log_tag;
    NtpClockDomain *_domain = nullptr;
};

}//namespace mediakit

#endif //ZLMEDIAKIT_STAMP_H
