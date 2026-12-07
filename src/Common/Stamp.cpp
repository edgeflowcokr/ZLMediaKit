/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "Stamp.h"

// 时间戳最大允许跳变3秒，主要是防止网络抖动导致的跳变  [AUTO-TRANSLATED:144154de]
// Timestamp maximum allowable jump is 3 seconds, mainly to prevent network jitter caused by the jump
#define MAX_DELTA_STAMP (3 * 1000)
#define STAMP_LOOP_DELTA (60 * 1000)
#define MAX_CTS 500
#define ABS(x) ((x) > 0 ? (x) : (-x))

using namespace toolkit;

namespace mediakit {

DeltaStamp::DeltaStamp() {
    // 时间戳最大允许跳跃300ms  [AUTO-TRANSLATED:2458e61f]
    // Timestamp maximum allowable jump is 300ms
    _max_delta = 300;
}

void DeltaStamp::reset() {
    _last_stamp = 0;
    _relative_stamp = 0;
    _last_delta = 1;
}

int64_t DeltaStamp::relativeStamp(int64_t stamp, bool enable_rollback) {
    _relative_stamp += deltaStamp(stamp, enable_rollback);
    return _relative_stamp;
}

int64_t DeltaStamp::relativeStamp() {
    return _relative_stamp;
}

int64_t DeltaStamp::deltaStamp(int64_t stamp, bool enable_rollback) {
    if (!_last_stamp) {
        // 第一次计算时间戳增量,时间戳增量为0  [AUTO-TRANSLATED:32944bd3]
        // Calculate the timestamp increment for the first time, the timestamp increment is 0
        if (stamp) {
            _last_stamp = stamp;
        }
        return 0;
    }

    int64_t ret = stamp - _last_stamp;
    if (ret >= 0) {
        // 时间戳增量为正，返回之  [AUTO-TRANSLATED:308dfb22]
        // The timestamp increment is positive, return it
        _last_stamp = stamp;
        // 在直播情况下，时间戳增量不得大于MAX_DELTA_STAMP，否则强制相对时间戳加1  [AUTO-TRANSLATED:c78c40d3]
        // In the live broadcast case, the timestamp increment must not be greater than MAX_DELTA_STAMP, otherwise the relative timestamp is forced to add 1
        if (ret > _max_delta) {
            needSync();
            return _last_delta;
        }
        _last_delta = ret;
        return ret;
    }

    // 时间戳增量为负，说明时间戳回环了或回退了  [AUTO-TRANSLATED:fd825d50]
    // The timestamp increment is negative, indicating that the timestamp has looped or retreated
    _last_stamp = stamp;
    if (!enable_rollback || -ret > _max_delta) {
        // 不允许回退或者回退太多了, 强制时间戳加1  [AUTO-TRANSLATED:152f5ffa]
        // Not allowed to retreat or retreat too much, force the timestamp to add 1
        needSync();
        return _last_delta;
    }
    return ret;
}

void DeltaStamp::setMaxDelta(size_t max_delta) {
    _max_delta = max_delta;
}

Stamp::Stamp() {
    // Live VBR sources can have valid GOP/arrival gaps above 300 ms. Clipping
    // each of those to the previous small delta compresses the media clock on
    // every GOP, so real-time consumers stall or discard frames to catch up.
    // Use the existing live discontinuity window; keep larger jumps bounded.
    // DeltaStamp's independent recorder policy remains unchanged.
    setMaxDelta(MAX_DELTA_STAMP);
}

void Stamp::setPlayBack(bool playback) {
    _playback = playback;
}

void Stamp::syncTo(Stamp &other, int count) {
    _need_sync += count;
    _sync_master = &other;
}

void Stamp::needSync() {
    ++_need_sync;
}

void Stamp::enableRollback(bool flag) {
    _enable_rollback = flag;
}

void Stamp::reset() {
    DeltaStamp::reset();
    _relative_stamp = 0;
    _last_dts_in = 0;
    _last_dts_out = 0;
    _last_pts_out = 0;
}

// 限制dts回退  [AUTO-TRANSLATED:6bc53b31]
// Limit dts retreat
void Stamp::revise(int64_t dts, int64_t pts, int64_t &dts_out, int64_t &pts_out, bool modifyStamp) {
    revise_l(dts, pts, dts_out, pts_out, modifyStamp);
    if (_playback) {
        // 回放允许时间戳回退  [AUTO-TRANSLATED:5d822118]
        // Playback allows timestamp rollback
        return;
    }

    if (dts_out < _last_dts_out) {
        // WarnL << "dts回退:" << dts_out << " < " << _last_dts_out;  [AUTO-TRANSLATED:c36316f5]
        // WarnL << "dts rollback:" << dts_out << " < " << _last_dts_out;
        dts_out = _last_dts_out;
        pts_out = _last_pts_out;
        return;
    }
    _last_dts_out = dts_out;
    _last_pts_out = pts_out;
}

// 音视频时间戳同步  [AUTO-TRANSLATED:58f1e95c]
// Audio and video timestamp synchronization
void Stamp::revise_l(int64_t dts, int64_t pts, int64_t &dts_out, int64_t &pts_out, bool modifyStamp) {
    revise_l2(dts, pts, dts_out, pts_out, modifyStamp);
    if (!_sync_master || modifyStamp || _playback) {
        // 自动生成时间戳或回放或同步完毕  [AUTO-TRANSLATED:a0b8f8bd]
        // Automatically generate timestamps or playback or synchronization is complete
        return;
    }

    // 需要同步时间戳  [AUTO-TRANSLATED:af93e8f8]
    // Need to synchronize timestamps
    if (_sync_master && _sync_master->_last_dts_in && (_need_sync || _sync_master->_need_sync)) {
        // 音视频dts当前时间差  [AUTO-TRANSLATED:716468a6]
        // Audio and video dts current time difference
        int64_t dts_diff = _last_dts_in - _sync_master->_last_dts_in;
        if (ABS(dts_diff) < 5000 || _need_sync > 3) {
            // 两种时间戳相差不得大于300ms
            dts_diff = _relative_stamp - _sync_master->_relative_stamp;
            // 强制同步音视频
            if (dts_diff > 300) {
                dts_diff = 0;
            } else if (dts_diff < -300) {
                dts_diff = 0;
            }
            // 如果绝对时间戳小于5秒，那么说明他们的起始时间戳是一致的，那么强制同步  [AUTO-TRANSLATED:5d11ef6a]
            // If the absolute timestamp is less than 5 seconds, then it means that their starting timestamps are consistent, then force synchronization
            auto target_stamp = _sync_master->_relative_stamp + dts_diff;
            if (target_stamp > _relative_stamp || _enable_rollback) {
                // 强制同步后，时间戳增加跳跃了，或允许回退  [AUTO-TRANSLATED:805424a9]
                // After forced synchronization, the timestamp increases jump, or allows rollback
                if (_relative_stamp == target_stamp) {
                    return;
                }
                TraceL << "Relative stamp changed: " << _relative_stamp << " -> " << target_stamp;
                _relative_stamp = target_stamp;
            } else {
                // 不允许回退, 则让另外一个Track的时间戳增长  [AUTO-TRANSLATED:428e8ce2]
                // Not allowed to rollback, then let the timestamp of the other Track increase
                target_stamp = _relative_stamp - dts_diff;
                if (_sync_master->_relative_stamp == target_stamp) {
                    return;
                }
                TraceL << "Relative stamp changed: " << _sync_master->_relative_stamp << " -> " << target_stamp;
                _sync_master->_relative_stamp = target_stamp;
            }
        }
        if (_need_sync) {
            --_need_sync;
        }
        if (_sync_master->_need_sync) {
            --_sync_master->_need_sync;
        }
    }
}

// 求取相对时间戳  [AUTO-TRANSLATED:122da805]
// Obtain the relative timestamp
void Stamp::revise_l2(int64_t dts, int64_t pts, int64_t &dts_out, int64_t &pts_out, bool modifyStamp) {
    if (!pts) {
        // 没有播放时间戳,使其赋值为解码时间戳  [AUTO-TRANSLATED:9ee71899]
        // There is no playback timestamp, set it to the decoding timestamp
        pts = dts;
    }

    if (_playback) {
        // 这是点播  [AUTO-TRANSLATED:f11fd173]
        // This is on-demand
        dts_out = dts;
        pts_out = pts;
        _relative_stamp = dts_out;
        _last_dts_in = dts;
        return;
    }

    // pts和dts的差值  [AUTO-TRANSLATED:3b145073]
    // The difference between pts and dts
    int64_t pts_dts_diff = pts - dts;

    if (_last_dts_in != dts) {
        // 时间戳发生变更  [AUTO-TRANSLATED:7344315c]
        // Timestamp changed
        if (modifyStamp) {
            // 内部自己生产时间戳  [AUTO-TRANSLATED:fae889e0]
            // Internal production of timestamps
            _relative_stamp = _ticker.elapsedTime();
        } else {
            _relative_stamp += deltaStamp(dts, _enable_rollback);
        }
        _last_dts_in = dts;
    }
    dts_out = _relative_stamp;

    // ////////////以下是播放时间戳的计算//////////////////  [AUTO-TRANSLATED:6c4a56a7]
    // ////////////The following is the calculation of the playback timestamp//////////////////
    if (ABS(pts_dts_diff) > MAX_CTS) {
        // 如果差值太大，则认为由于回环导致时间戳错乱了  [AUTO-TRANSLATED:1a11b5f3]
        // If the difference is too large, it is considered that the timestamp is messed up due to looping
        pts_dts_diff = 0;
    }

    pts_out = dts_out + pts_dts_diff;
}

void Stamp::setRelativeStamp(int64_t relativeStamp) {
    _relative_stamp = relativeStamp;
}

int64_t Stamp::getRelativeStamp() const {
    return _relative_stamp;
}

bool DtsGenerator::getDts(uint64_t pts, uint64_t &dts) {
    bool ret = false;
    if (pts == _last_pts) {
        // pts未变，说明dts也不会变，返回上次dts  [AUTO-TRANSLATED:dc0972e0]
        // pts does not change, indicating that dts will not change, return the last dts
        if (_last_dts) {
            dts = _last_dts;
            ret = true;
        }
    } else {
        // pts变了，尝试计算dts  [AUTO-TRANSLATED:f527d0f6]
        // pts changed, try to calculate dts
        ret = getDts_l(pts, dts);
        if (ret) {
            // 获取到了dts，保存本次结果  [AUTO-TRANSLATED:d6a5ce6d]
            // Get the dts, save the current result
            _last_dts = dts;
        }
    }

    if (!ret) {
        if (_dts_restart_count) {
            // B프레임이 확인된 재판정 구간에서는 새 잠정 DTS를 유지한다.
            // 다시 dts=pts로 보내면 P의 급증과 B의 역행을 Relative가 중복 누적한다.
            // 더 작은 PTS가 오면 기준을 낮춰 잠정 DTS도 PTS를 넘지 않게 한다.
            if (pts < _last_dts) {
                _last_dts = pts;
            }
            dts = _last_dts;
        } else {
            // 첫 판정 전의 임시 dts=pts는 유지하므로 I/P 스트림 동작은 바뀌지 않는다.
            dts = pts;
        }
    }

    // 记录上次pts  [AUTO-TRANSLATED:4ecd474b]
    // Record the last pts
    _last_pts = pts;
    return ret;
}

// 该算法核心思想是对pts进行排序，排序好的pts就是dts。  [AUTO-TRANSLATED:efb36e04]
// The core idea of this algorithm is to sort the pts, and the sorted pts is the dts.
// 排序有一定的滞后性，那么需要加上排序导致的时间戳偏移量  [AUTO-TRANSLATED:5ada843a]
// Sorting has a certain lag, so it is necessary to add the timestamp offset caused by sorting
bool DtsGenerator::getDts_l(uint64_t pts, uint64_t &dts) {
    if (_max_pts_seen > pts && _max_pts_seen - pts > MAX_DELTA_STAMP) {
        // 3초 넘는 역행은 B프레임 재정렬(수백 ms 이내)이 아니라 시간축 불연속이다(출처 시계 재설정·SR 재기준 등).
        // B프레임 재판정으로 받으면 PTS 가 직전 최대값을 넘을 때까지 dts 를 붙잡아 시각이 멈춘다
        // (2026-12-07 .5 HITRON: 카메라 NTP 가 228일 뒤라 영원히 멈춤, 정렬 버퍼도 끝없이 커짐).
        // 새 스트림처럼 판정을 처음부터 다시 한다 — 판정 전에는 dts=pts 라 멈추지 않는다.
        // 재판정 상한(_dts_restart_count)도 새 시간축 기준으로 다시 센다(남기면 판정 전 dts 를 0 으로 붙잡는다).
        const auto count = _discontinuity_count + 1;
        if (count == 1 || count % 100 == 0) {
            WarnL << "[stamp] PTS 시간축 불연속 — DTS 판정 초기화: pts=" << pts << ", 이전 최대 pts=" << _max_pts_seen
                  << ", 역행=" << (_max_pts_seen - pts) << "ms, 누적 횟수=" << count << " (1회·100회마다 기록)";
        }
        *this = DtsGenerator();
        _discontinuity_count = count;
    }
    if (pts > _max_pts_seen) {
        _max_pts_seen = pts;
    }

    if (_sorter_max_size == 1) {
        // 기존 판정은 최대 PTS 사이의 프레임 수를 두 번 관찰하므로 B1부터 받으면
        // 오름차순인 초반 B프레임만 보고 크기 1로 확정할 수 있다. 이후 역행을 재검사한다.
        // B가 없는 I/P 스트림은 PTS가 비감소하므로 기존 dts=pts 반환을 유지한다.
        // 비교와 최대값 갱신만 추가하며 정렬·할당·재판정 없이 기존 상수 시간 경로를 따른다.
        if (pts >= _last_max_pts) {
            _last_max_pts = pts;
            dts = pts;
            return true;
        }

        constexpr size_t max_restarts = 8;
        if (_dts_restart_count >= max_restarts) {
            if (!_dts_restart_limit_warned) {
                WarnL << "[stamp] DTS 판정 재시작 상한 도달: PTS가 직전 최대값보다 작음, pts=" << pts
                      << ", 이전 최대 pts=" << _last_max_pts << ", 누적 횟수=" << _dts_restart_count
                      << ", 상한=" << max_restarts << ", 마지막 판정 유지";
                _dts_restart_limit_warned = true;
            }
            dts = pts;
            return true;
        }

        ++_dts_restart_count;
        WarnL << "[stamp] B프레임 감지 — DTS 판정 재시작: PTS가 직전 최대값보다 작음, pts=" << pts
              << ", 이전 최대 pts=" << _last_max_pts << ", 누적 횟수=" << _dts_restart_count;
        _sorter_max_size = 0;
        _count_sorter_max_size = 0;
        _frames_since_last_max_pts = 0;
        _pts_sorter.clear();
        _dts_pts_offset = 0;
        _last_dts = pts; // 이전 판정의 DTS 대신 현재 입력을 재판정의 새 잠정 기준으로 쓴다.
        // 직전 최대 PTS는 보존해 현재 B프레임부터 하강 구간을 센다.
        // 누적 횟수와 상한 경고 상태도 보존해 반복 재시작과 로그를 제한한다.
    }

    if (!_sorter_max_size) {
        // 尚未计算出pts排序列队长度(也就是P帧间B帧个数)  [AUTO-TRANSLATED:8bedb754]
        // The length of the pts sorting queue (that is, the number of B frames between P frames) has not been calculated yet
        if (pts > _last_max_pts) {
            // pts时间戳增加了，那么说明这帧画面不是B帧(说明是P帧或关键帧)  [AUTO-TRANSLATED:4c5ef2b8]
            // The pts timestamp has increased, which means that this frame is not a B frame (it means it is a P frame or a key frame)
            if (_frames_since_last_max_pts && _count_sorter_max_size++ > 0) {
                // 已经出现多次非B帧的情况，那么我们就能知道P帧间B帧的个数  [AUTO-TRANSLATED:fd747b3c]
                // There have been multiple non-B frames, so we can know the number of B frames between P frames
                _sorter_max_size = _frames_since_last_max_pts;
                // 我们记录P帧间时间间隔(也就是多个B帧时间戳增量累计)  [AUTO-TRANSLATED:66c0cc14]
                // We record the time interval between P frames (that is, the cumulative increment of multiple B frame timestamps)
                _dts_pts_offset = (pts - _last_max_pts);
                // 除以2，防止dts大于pts  [AUTO-TRANSLATED:52b5b3ab]
                // Divide by 2 to prevent dts from being greater than pts
                _dts_pts_offset /= 2;
            }
            // 遇到P帧或关键帧，连续B帧计数清零  [AUTO-TRANSLATED:537bb54d]
            // When encountering a P frame or a key frame, the continuous B frame count is cleared
            _frames_since_last_max_pts = 0;
            // 记录上次非B帧的pts时间戳(同时也是dts)，用于统计连续B帧时间戳增量  [AUTO-TRANSLATED:194f8cdb]
            // Record the pts timestamp of the last non-B frame (which is also dts), used to count the continuous B frame timestamp increment
            _last_max_pts = pts;
        }
        // 如果pts时间戳小于上一个P帧，那么断定这个是B帧,我们记录B帧连续个数  [AUTO-TRANSLATED:1a7e33e2]
        // If the pts timestamp is less than the previous P frame, then it is determined that this is a B frame, and we record the number of consecutive B frames
        ++_frames_since_last_max_pts;
    }

    // pts放入排序缓存列队，缓存列队最大等于连续B帧个数  [AUTO-TRANSLATED:ff598a97]
    // Put pts into the sorting cache queue, the maximum cache queue is equal to the number of consecutive B frames
    _pts_sorter.emplace(pts);

    if (_sorter_max_size > 1 && _pts_sorter.size() > _sorter_max_size) {
        // 如果启用了pts排序(意味着存在B帧)，并且pts排序缓存列队长度大于连续B帧个数，  [AUTO-TRANSLATED:002c0d03]
        // If pts sorting is enabled (meaning there are B frames), and the length of the pts sorting cache queue is greater than the number of consecutive B frames,
        // 意味着后续的pts都会比最早的pts大，那么说明可以取出最早的pts了，这个pts将当做该帧的dts基准  [AUTO-TRANSLATED:86b8f679]
        // It means that the subsequent pts will be larger than the earliest pts, which means that the earliest pts can be taken out, and this pts will be used as the dts baseline for this frame
        auto it = _pts_sorter.begin();

        // 由于该pts是前面偏移了个_sorter_max_size帧的pts(也就是那帧画面的dts),  [AUTO-TRANSLATED:eb3657aa]
        // Since this pts is the pts of the previous _sorter_max_size frames (that is, the dts of that frame),
        // 那么我们加上时间戳偏移量，基本等于该帧的dts  [AUTO-TRANSLATED:245aac6e]
        // Then we add the timestamp offset, which is basically equal to the dts of this frame
        dts = *it + _dts_pts_offset;
        if (dts > pts) {
            // dts不能大于pts(基本不可能到达这个逻辑)  [AUTO-TRANSLATED:847c4531]
            // dts cannot be greater than pts (it is basically impossible to reach this logic)
            dts = pts;
        }

        // pts排序缓存出列  [AUTO-TRANSLATED:8b580191]
        // pts sorting cache dequeue
        _pts_sorter.erase(it);
        return true;
    }

    // 排序缓存尚未满  [AUTO-TRANSLATED:3f502460]
    // The sorting cache is not full yet
    return false;
}

void NtpStamp::setNtpStamp(uint32_t rtp_stamp, uint64_t ntp_stamp_ms) {
    if (!ntp_stamp_ms || !rtp_stamp) {
        // 实测发现有些rtsp服务器发送的rtp时间戳和ntp时间戳一直为0  [AUTO-TRANSLATED:d3c200fc]
        // It has been found that some rtsp servers send rtp timestamps and ntp timestamps that are always 0
        WarnL << "Invalid sender report rtcp, ntp_stamp_ms = " << ntp_stamp_ms << ", rtp_stamp = " << rtp_stamp;
        return;
    }
    update(rtp_stamp, ntp_stamp_ms * 1000);
    _continuous_anchor = false;
    _provisional_clock = false;
    _sr_offset_us = 0;
    _last_sr_ntp_ms = 0;
    _pending_phase_us = 0;
    _slew_remainder = 0;
    _phase_warning_emitted = false;
}

void NtpStamp::resetContinuousAnchor() {
    // SR 없이 잠정 시계만 쓰던 출처도 새 출처는 새 기준에서 시작한다(옛 RTP 기준을 이어받지 않게).
    if (!_continuous_anchor && !_provisional_clock) {
        return;
    }
    // 출처가 같으니 로그 이름·경고 억제 상태·공유 시계 영역은 남긴다(재접속마다 같은 경고 반복 방지).
    auto tag = std::move(_log_tag);
    const auto last_warning_ms = _last_clock_warning_ms;
    const auto suppressed = _suppressed_clock_warnings;
    const auto domain = _domain;
    *this = NtpStamp();
    _log_tag = std::move(tag);
    _last_clock_warning_ms = last_warning_ms;
    _suppressed_clock_warnings = suppressed;
    _domain = domain;
}

bool NtpStamp::allowClockWarning(uint32_t &suppressed) {
    const auto now_ms = getCurrentMillisecond();
    if (_last_clock_warning_ms && now_ms - _last_clock_warning_ms < 60 * 1000) {
        ++_suppressed_clock_warnings;
        return false;
    }
    _last_clock_warning_ms = now_ms;
    suppressed = _suppressed_clock_warnings;
    _suppressed_clock_warnings = 0;
    return true;
}

void NtpStamp::setNtpStampContinuous(uint32_t rtp_stamp, uint64_t ntp_stamp_ms) {
    const auto &tag = _log_tag.empty() ? std::string("(unnamed rtp)") : _log_tag;
    uint32_t suppressed = 0;
    if (!rtp_stamp || !ntp_stamp_ms || ntp_stamp_ms > uint64_t(INT64_MAX) / 1000) {
        // 값이 0 이거나 범위를 넘는 SR 은 기준으로 쓸 수 없다. 패킷 시계는 그대로 이어 간다.
        if (allowClockWarning(suppressed)) {
            WarnL << "[ntp] " << tag << ": 쓸 수 없는 SR 무시(rtp=" << rtp_stamp << ", ntp_ms=" << ntp_stamp_ms << ")"
                  << (suppressed ? ", 그간 억제한 경고 " + std::to_string(suppressed) + "건" : std::string());
        }
        return;
    }
    // SR 전에 이미 로컬 시계(잠정 기준)로 프레임 시각을 내보낸 출처의 첫 SR.
    const bool adopt_provisional = !_continuous_anchor && _provisional_clock && _sample_rate && _last_ntp_stamp_us;
    if (!adopt_provisional && (!_continuous_anchor || !_sample_rate || !_last_ntp_stamp_us)) {
        // 아직 내보낸 시각이 없으면 SR 을 그대로 정확한 기준으로 삼는다(정상 카메라: SR 이 첫 패킷보다 먼저 온다).
        setNtpStamp(rtp_stamp, ntp_stamp_ms);
        _continuous_anchor = true;
        _last_sr_ntp_ms = ntp_stamp_ms;
        _last_sr_rtp_stamp = rtp_stamp;
        if (_domain) {
            const auto wall_us = int64_t(getCurrentMicrosecond(true));
            if (!_domain->known) {
                // 이 출처에서 처음 정해지는 시계 영역: 카메라 NTP 그대로(다른 트랙이 이 영역을 따른다).
                _domain->known = true;
                _domain->shift_us = int64_t(ntp_stamp_ms * 1000) - wall_us;
            } else {
                // 다른 트랙이 이미 다른 영역(예: SR 전 잠정 시계 = 이 서버 시계)으로 시각을 냈다. 그 영역과 3초 이상
                // 다르면 이 트랙도 그 영역으로 옮겨 음성·영상이 서로 다른 시계에 고정되지 않게 한다.
                const auto mismatch_us = int64_t(ntp_stamp_ms * 1000) - (wall_us + _domain->shift_us);
                if (mismatch_us <= -MAX_DELTA_STAMP * 1000 || mismatch_us >= MAX_DELTA_STAMP * 1000) {
                    _sr_offset_us = mismatch_us;
                    update(rtp_stamp, uint64_t(int64_t(ntp_stamp_ms * 1000) - mismatch_us));
                    if (allowClockWarning(suppressed)) {
                        WarnL << "[ntp] " << tag << ": SR 시계가 같은 출처 다른 트랙의 시계 영역과 " << mismatch_us / 1000
                              << "ms 다름(SR NTP=" << ntp_stamp_ms << "ms) — 그 영역으로 옮겨 기준을 잡음"
                              << (suppressed ? ", 그간 억제한 경고 " + std::to_string(suppressed) + "건" : std::string());
                    }
                }
            }
        }
        return;
    }
    if (!adopt_provisional) {
        // 늦게 온·중복·같은 RTP 순간의 SR 은 새 정보가 없다.
        const auto report_ticks = static_cast<int32_t>(rtp_stamp - _last_sr_rtp_stamp);
        if (report_ticks <= 0) return;
        // RTP 는 앞섰는데 NTP 가 그대로이거나 뒤로 갔다: 출처 SR 시계가 멈췄거나 뒤로 재설정됐다.
        // 이 SR 은 쓰지 않는다 — 패킷 시계는 RTP 진행을 그대로 따르므로 멈추거나 튀지 않는다.
        if (ntp_stamp_ms <= _last_sr_ntp_ms) {
            if (allowClockWarning(suppressed)) {
                WarnL << "[ntp] " << tag << ": SR NTP 가 앞서지 않음(" << _last_sr_ntp_ms << " -> " << ntp_stamp_ms
                      << "ms, RTP +" << report_ticks << "틱) — 출처 SR 시계 정지·역행, 이 SR 은 무시하고 RTP 진행을 따름"
                      << (suppressed ? ", 그간 억제한 경고 " + std::to_string(suppressed) + "건" : std::string());
            }
            return;
        }
    }
    const auto delta_ticks = static_cast<int32_t>(rtp_stamp - _last_rtp_stamp);
    const auto delta_ms = int64_t(delta_ticks) * 1000 / _sample_rate;
    if (delta_ms <= -MAX_DELTA_STAMP || delta_ms >= MAX_DELTA_STAMP) return;

    if (adopt_provisional) {
        // 예전에는 여기서 시계를 SR 로 다시 잡았다. 카메라 NTP 가 로컬 시계와 다르면 프레임 시각이 그 차만큼 튀고,
        // 뒤로 튀면 하류 DtsGenerator 가 B프레임으로 오인해 dts 를 붙잡아 시각이 멈췄다(2026-12-07 .5 HITRON, 228일 뒤).
        // 이제 패킷 시계는 이어 가고, 카메라 시계와 로컬 시계의 차가 3초 이상이면 그 차를 영역 차로 둔다.
        // 3초 미만이면 차를 두지 않고 아래에서 카메라 NTP 쪽으로 천천히 기울인다(음성·영상 위상도 그 기준으로 맞춰진다).
        // 잠정 시계 = 이 서버 시계 + 공유 영역 차(다른 트랙이 먼저 정했으면 그 영역).
        const auto shift_us = (_domain && _domain->known) ? _domain->shift_us : 0;
        const auto domain_us = int64_t(ntp_stamp_ms * 1000) - (int64_t(getCurrentMicrosecond(true)) + shift_us);
        _sr_offset_us = (domain_us > -MAX_DELTA_STAMP * 1000 && domain_us < MAX_DELTA_STAMP * 1000) ? 0 : domain_us;
        if (_sr_offset_us && allowClockWarning(suppressed)) {
            WarnL << "[ntp] " << tag << ": 출처 SR 시계가 이 서버 시계와 " << _sr_offset_us / 1000
                  << "ms 다름(SR NTP=" << ntp_stamp_ms << "ms) — 시계를 SR 로 다시 잡지 않고 패킷 시계를 이어 감(RTP 진행 기준)"
                  << (suppressed ? ", 그간 억제한 경고 " + std::to_string(suppressed) + "건" : std::string());
        }
        _continuous_anchor = true;
        _provisional_clock = false;
    }

    // Predict the report's RTP instant without advancing the live packet clock.
    auto prediction = *this;
    prediction._pending_phase_us = 0;
    const auto predicted_us = prediction.getNtpStampUS(rtp_stamp, _sample_rate);
    auto error_us = int64_t(ntp_stamp_ms * 1000) - _sr_offset_us - int64_t(predicted_us);
    if (error_us <= -MAX_DELTA_STAMP * 1000 || error_us >= MAX_DELTA_STAMP * 1000) {
        // SR 이 지금 패킷 시계와 3초 이상 어긋난다(카메라 시계 재설정, SR 의 NTP·RTP 쌍 불일치 등).
        // 0.1% 로 기울여 쫓으면 사실상 끝나지 않고 그동안 시각이 실시간보다 빠르거나 느리게 흐르므로,
        // 그 차를 영역 차로 흡수하고 패킷 시계는 RTP 진행을 그대로 따른다(멈추지도 튀지도 않음).
        _sr_offset_us += error_us;
        if (allowClockWarning(suppressed)) {
            WarnL << "[ntp] " << tag << ": SR 이 패킷 시계와 " << error_us / 1000
                  << "ms 어긋남 — SR 기준을 다시 잡고 패킷 시계는 RTP 진행을 따름"
                  << (suppressed ? ", 그간 억제한 경고 " + std::to_string(suppressed) + "건" : std::string());
        }
        error_us = 0;
    } else if (!_phase_warning_emitted && (error_us > 100000 || error_us < -100000)) {
        WarnL << "Live RTSP sender-report phase disagreement: " << error_us / 1000
              << " ms; keep packet clock continuous and slew phase (" << tag << ")";
        _phase_warning_emitted = true;
    }
    // Never rebase the live packet clock when an SR arrives. Pay down the
    // phase error over subsequent advancing RTP instants, including audio and
    // sub-millisecond cadence; duplicate/reordered packets have no slew budget.
    _pending_phase_us = error_us;
    _last_sr_ntp_ms = ntp_stamp_ms;
    _last_sr_rtp_stamp = rtp_stamp;
}

void NtpStamp::update(uint32_t rtp_stamp, uint64_t ntp_stamp_us) {
    _last_rtp_stamp = rtp_stamp;
    _last_ntp_stamp_us = ntp_stamp_us;
}

uint64_t NtpStamp::getNtpStamp(uint32_t rtp_stamp, uint32_t sample_rate) {
    if (sample_rate) _sample_rate = sample_rate;
    if (rtp_stamp == _last_rtp_stamp) {
        return _last_ntp_stamp_us / 1000;
    }
    return getNtpStampUS(rtp_stamp, sample_rate) / 1000;
}

uint64_t NtpStamp::getNtpStampUS(uint32_t rtp_stamp, uint32_t sample_rate) {
    if (!_last_ntp_stamp_us) {
        // 尚未收到sender report rtcp包，那么赋值为本地系统时间戳吧  [AUTO-TRANSLATED:c9056069]
        // The sender report rtcp packet has not been received yet, so assign it to the local system timestamp
        // 같은 출처의 다른 트랙이 시계 영역을 이미 정했으면 그 영역에서 시작한다(음성·영상 기준 일치).
        auto now_us = int64_t(getCurrentMicrosecond(true));
        if (_domain) {
            if (_domain->known) {
                now_us += _domain->shift_us;
            } else {
                _domain->known = true;
                _domain->shift_us = 0;
            }
        }
        update(rtp_stamp, uint64_t(now_us));
        // 라이브 첫 SR 이 이 잠정 시계를 다시 잡지 않고 이어 가도록 표시한다(setNtpStampContinuous).
        _provisional_clock = true;
    }

    // rtp时间戳正增长  [AUTO-TRANSLATED:4d3c87d1]
    // The rtp timestamp is increasing
    if (rtp_stamp >= _last_rtp_stamp) {
        // Keep legacy/VOD conversion unchanged. Only the continuous live clock
        // needs exact integer ticks so short cadence does not consume its slew.
        auto diff_us = _continuous_anchor
            ? static_cast<int64_t>(uint64_t(rtp_stamp - _last_rtp_stamp) * 1000000 / sample_rate)
            : static_cast<int64_t>((rtp_stamp - _last_rtp_stamp) / (sample_rate / 1000000.0f));
        if (diff_us < MAX_DELTA_STAMP * 1000) {
            // 时间戳正常增长  [AUTO-TRANSLATED:db60e84a]
            // The timestamp is increasing normally
            int64_t correction_us = 0;
            if (_continuous_anchor && _pending_phase_us && diff_us > 0) {
                const auto elapsed = uint64_t(diff_us) + _slew_remainder;
                const auto budget = (std::min)(int64_t(elapsed / 1000), diff_us);
                _slew_remainder = elapsed % 1000;
                correction_us = _pending_phase_us > budget ? budget : _pending_phase_us < -budget ? -budget : _pending_phase_us;
                _pending_phase_us -= correction_us;
            }
            update(rtp_stamp, uint64_t(int64_t(_last_ntp_stamp_us) + diff_us + correction_us));
            return _last_ntp_stamp_us;
        }

        // 时间戳大幅跳跃  [AUTO-TRANSLATED:c8585a51]
        // The timestamp jumps significantly
        uint64_t loop_delta_hz = STAMP_LOOP_DELTA * sample_rate / 1000;
        if (_last_rtp_stamp < loop_delta_hz && rtp_stamp > UINT32_MAX - loop_delta_hz) {
            // 应该是rtp时间戳溢出+乱序  [AUTO-TRANSLATED:13529fd6]
            // It should be rtp timestamp overflow + out of order
            uint64_t max_rtp_us = uint64_t(UINT32_MAX) * 1000000 / sample_rate;
            return _last_ntp_stamp_us + diff_us - max_rtp_us;
        }
        // 不明原因的时间戳大幅跳跃，直接返回上次值  [AUTO-TRANSLATED:952b769c]
        // The timestamp jumps significantly for unknown reasons, directly return the last value
        WarnL << "rtp stamp abnormal increased:" << _last_rtp_stamp << " -> " << rtp_stamp;
        update(rtp_stamp, _last_ntp_stamp_us);
        return _last_ntp_stamp_us;
    }

    // rtp时间戳负增长  [AUTO-TRANSLATED:54a7f797]
    // The rtp timestamp is decreasing
    auto diff_us = _continuous_anchor
        ? static_cast<int64_t>(uint64_t(_last_rtp_stamp - rtp_stamp) * 1000000 / sample_rate)
        : static_cast<int64_t>((_last_rtp_stamp - rtp_stamp) / (sample_rate / 1000000.0f));
    if (diff_us < MAX_DELTA_STAMP * 1000) {
        // 正常范围的时间戳回退，说明收到rtp乱序了  [AUTO-TRANSLATED:f691d5bf]
        // The timestamp retreats within the normal range, indicating that the rtp is out of order
        return _last_ntp_stamp_us - diff_us;
    }

    // 时间戳大幅度回退  [AUTO-TRANSLATED:0ad69100]
    // The timestamp retreats significantly
    uint64_t loop_delta_hz = STAMP_LOOP_DELTA * sample_rate / 1000;
    if (rtp_stamp < loop_delta_hz && _last_rtp_stamp > UINT32_MAX - loop_delta_hz) {
        // 确定是时间戳溢出  [AUTO-TRANSLATED:322274c3]
        // Determine if it is a timestamp overflow
        uint64_t max_rtp_us = uint64_t(UINT32_MAX) * 1000000 / sample_rate;
        update(rtp_stamp, _last_ntp_stamp_us + (max_rtp_us - diff_us));
        return _last_ntp_stamp_us;
    }
    // 不明原因的时间戳回退，直接返回上次值  [AUTO-TRANSLATED:c5105c14]
    // Timestamp rollback for unknown reasons, return the last value directly
    WarnL << "rtp stamp abnormal reduced:" << _last_rtp_stamp << " -> " << rtp_stamp;
    update(rtp_stamp, _last_ntp_stamp_us);
    return _last_ntp_stamp_us;
}

} // namespace mediakit
