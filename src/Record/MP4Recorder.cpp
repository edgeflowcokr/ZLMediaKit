/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifdef ENABLE_MP4
#include <cerrno>
#include <ctime>
#include <sys/stat.h>
#if defined(_WIN32)
#include <sys/utime.h>
#else
#include <utime.h>
#endif
#include "Util/File.h"
#include "Common/config.h"
#include "MP4Recorder.h"
#include "Thread/WorkThreadPool.h"
#include "MP4Muxer.h"
#include "RecordCrypto.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

int setRecordFileMtime(const std::string &path, time_t mtime) {
#if defined(_WIN32)
    struct _utimbuf times;
    times.actime = mtime;
    times.modtime = mtime;
    const int ret = _utime(path.data(), &times);
#else
    struct utimbuf times;
    times.actime = mtime;
    times.modtime = mtime;
    const int ret = utime(path.data(), &times);
#endif
    const int saved_errno = errno;
    if (ret != 0) {
        // 파일은 이미 정상 게시됐다. mtime 보정만 실패하면 재생 End 가 쓰기 완료 시각으로 남는다(재생은 가능).
        WarnL << "[recording-mtime-failed] path=" << path << " mtime=" << mtime << " errno=" << saved_errno;
    }
    errno = saved_errno;
    return ret;
}

time_t recordFileEndTime(const std::string &path, time_t start, float pts_seconds, time_t last_ingest) {
    const time_t by_pts = start + static_cast<time_t>(pts_seconds + 0.5f);
    time_t end = by_pts;
    if (last_ingest && last_ingest + 1 < end) end = last_ingest + 1;
    const time_t now = ::time(NULL);
    if (end > now) end = now; // 어떤 경우에도 미래 시각은 쓰지 않는다
    if (end < start) end = start;
    if (by_pts - end >= 5) {
        WarnL << "[recording-end-clamped] path=" << path << " start=" << start << " pts_seconds=" << pts_seconds
              << " last_ingest=" << last_ingest << " end=" << end << " (pts 길이가 수신 시간보다 " << (by_pts - end)
              << "초 김 — 카메라 클럭이 실시간보다 빠름)";
    }
    return end;
}

MP4Recorder::MP4Recorder(const MediaTuple &tuple, const string &path, size_t max_second, bool inline_close) : _inline_close(inline_close) {
    // ///record 业务逻辑//////  [AUTO-TRANSLATED:2e78931a]
    // ///record Business Logic//////
    static_cast<MediaTuple &>(_info) = tuple;
    _info.folder = path;
    GET_CONFIG(uint32_t, s_max_second, Protocol::kMP4MaxSecond);
    _max_second = max_second ? max_second : s_max_second;
}

MP4Recorder::~MP4Recorder() {
    try {
        flush();
        closeFile();
    } catch (std::exception &ex) {
        WarnL << ex.what();
    }
}

void MP4Recorder::createFile() {
    closeFile();
    _rotate_requested.store(false); // 요청은 새 조각을 여는 것으로 소비된다(열기에 실패해도 다음 요청을 받는다)
    // 파일명·날짜 폴더·start_time 은 첫 프레임의 "수신" 벽시계로 정한다. 처리 시각(::time)을 쓰면 비동기 쓰기 큐가
    // SMR 정지로 밀린 만큼 세그먼트가 늦게 표시되고(백엔드 재생은 파일명 앞 19자=Start), 자정 근처엔 날짜 폴더도 틀린다.
    const time_t start = _ingest_wall ? _ingest_wall : ::time(NULL);
    _last_ingest_wall = 0; // 새 파일(이전 파일 마감은 위 closeFile 에서 이미 값을 가져갔다)
    auto date = getTimeStr("%Y-%m-%d", start);
    auto file_name = date + "-" + getTimeStr("%H-%M-%S", start) + "-" + std::to_string(_file_index++) + ".mp4";
    auto full_path = _info.folder + date + "/" + file_name;
    auto full_path_tmp = _info.folder + date + "/." + file_name;

    // ///record 业务逻辑//////  [AUTO-TRANSLATED:2e78931a]
    // ///record Business Logic//////
    _info.start_time = start;
    _info.file_name = file_name;
    _info.file_path = full_path;
    GET_CONFIG(string, appName, Record::kAppName);
    _info.url = appName + "/" + _info.app + "/" + _info.stream + "/" + date + "/" + file_name;

    try {
        _muxer = std::make_shared<MP4Muxer>();
        TraceL << "Open tmp mp4 file: " << full_path_tmp;
        // 암호화 녹화면 키 API 에 게시 경로(full_path)를 넘기고, 사이드카는 임시 이름 옆(.<name>.mp4.efenc)에 쓴다.
        _muxer->openMP4(full_path_tmp, _info.app, _info.stream, full_path);
        _key_failed = false;
        for (auto &track :_tracks) {
            // 添加track  [AUTO-TRANSLATED:80ae762a]
            // Add track
            _muxer->addTrack(track);
        }
        _full_path_tmp = full_path_tmp;
        _slice_start_wall.store(start);
    } catch (recordcrypto::KeyUnavailable &) {
        // 평문 저장 금지: 이 조각은 녹화하지 않는다(MP4Muxer 가 사유를 ErrorL 로 남겼다). 녹화기 실패로 올리지 않고
        // 다음 조각 시각에 다시 키를 요청한다(inputFrame 의 _key_failed 판정).
        _muxer = nullptr;
        _key_failed = true;
    } catch (std::exception &ex) {
        WarnL << ex.what();
        _muxer = nullptr;
        if (_inline_close) throw;
    }
}

void MP4Recorder::asyncClose() {
    auto muxer = std::move(_muxer);
    auto full_path_tmp = _full_path_tmp;
    auto info = _info;
    auto io_trace = muxer->ioTrace();
    const time_t last_ingest = _last_ingest_wall;
    // closeMP4 가 암호화 상태를 비우므로 먼저 읽는다. 암호화 조각이면 사이드카를 mp4 와 짝으로 지우고·옮긴다.
    const bool encrypted = muxer->encrypted();
    TraceL << "Start close tmp mp4 file: " << full_path_tmp;
    auto finish = [muxer, full_path_tmp, info, last_ingest, io_trace, encrypted]() mutable {
        info.time_len = muxer->getDuration() / 1000.0f;
        // 关闭mp4可能非常耗时，所以要放在后台线程执行  [AUTO-TRANSLATED:a7378a11]
        // Closing mp4 can be very time-consuming, so it should be executed in the background thread
        TraceL << "Closing tmp mp4 file: " << full_path_tmp;
        io_trace->measure(RecordIoOp::MuxerClose, 0, [&]() { muxer->closeMP4(); return 0; }, [](int) { return false; });
        TraceL << "Closed tmp mp4 file: " << full_path_tmp;
        if (!full_path_tmp.empty()) {
            // 获取文件大小  [AUTO-TRANSLATED:7b90eb41]
            // Get file size
            info.file_size = io_trace->measure(RecordIoOp::FileSize, 0, [&]() { return File::fileSize(full_path_tmp); }, [](uint64_t) { return false; });
            if (info.file_size < 1024) {
                // 录像文件太小，删除之  [AUTO-TRANSLATED:923d27c3]
                // The recording file is too small, delete it
                io_trace->measure(RecordIoOp::Remove, 0, [&]() { return File::delete_file(full_path_tmp); }, [](int r) { return r != 0; });
                if (encrypted && File::delete_file(recordcrypto::sidecarPath(full_path_tmp), false, false) != 0) {
                    WarnL << "[record-encrypt] 작은 조각 사이드카 삭제 실패 path=" << recordcrypto::sidecarPath(full_path_tmp);
                }
                return;
            }
            // 암호화 조각: mp4 보다 사이드카를 먼저 게시한다(사이드카 없는 암호 mp4 가 평문처럼 읽히는 순간을 없앤다).
            const auto sidecar_tmp = recordcrypto::sidecarPath(full_path_tmp);
            const auto sidecar_final = recordcrypto::sidecarPath(info.file_path);
            if (encrypted && rename(sidecar_tmp.data(), sidecar_final.data()) != 0) {
                ErrorL << "[recording-finalize-failed] 암호화 사이드카 게시 실패 source=" << sidecar_tmp << " destination=" << sidecar_final
                       << " errno=" << errno;
                return; // 사이드카 없이 암호 mp4 를 게시·통지하지 않는다.
            }
            // 临时文件名改成正式文件名，防止mp4未完成时被访问  [AUTO-TRANSLATED:541a6f00]
            // Change the temporary file name to the official file name to prevent access to the mp4 before it is completed
            if (io_trace->measure(RecordIoOp::Rename, 0, [&]() { return rename(full_path_tmp.data(), info.file_path.data()); }, [](int r) { return r != 0; }) != 0) {
                ErrorL << "[recording-finalize-failed] source=" << full_path_tmp << " destination=" << info.file_path;
                if (encrypted && rename(sidecar_final.data(), sidecar_tmp.data()) != 0) {
                    ErrorL << "[recording-finalize-failed] 암호화 사이드카 되돌리기 실패 path=" << sidecar_final;
                }
                return; // Never announce a file that was not successfully published.
            }
            // End(mtime) = min(시작 + 길이, 마지막 수신 + 1초, 지금). 마감(쓰기 완료)이 큐 지연으로 늦어도 재생 타임라인
            // End 가 밀리지 않게, 카메라 클럭이 빨라도 다음 세그먼트 Start 를 넘거나 미래가 되지 않게.
            io_trace->measure(RecordIoOp::Mtime, 0, [&]() {
                return setRecordFileMtime(info.file_path, recordFileEndTime(info.file_path, info.start_time, info.time_len, last_ingest));
            }, [](int r) { return r != 0; });
        }
        TraceL << "Emit mp4 record event: " << info.file_path;
        // 触发mp4录制切片生成事件  [AUTO-TRANSLATED:9959dcd4]
        // Trigger mp4 recording slice generation event
        NOTICE_EMIT(BroadcastRecordMP4Args, Broadcast::kBroadcastRecordMP4, info);
    };
    // The bounded recording worker already owns this call. Do not enqueue
    // unlimited finalizers on a shared pool if a storage device stops responding.
    if (_inline_close) finish();
    else WorkThreadPool::Instance().getExecutor()->async(std::move(finish));
}

void MP4Recorder::closeFile() {
    if (_muxer) {
        asyncClose();
        _muxer = nullptr;
    }
    _slice_start_wall.store(0);
}

MP4Recorder::RotateResult MP4Recorder::requestRotate(uint32_t min_age_sec, uint32_t &age_sec) {
    age_sec = 0;
    const time_t start = _slice_start_wall.load();
    if (!start) return RotateResult::NoFile;
    const time_t now = ::time(NULL);
    age_sec = now > start ? (uint32_t)(now - start) : 0;
    if (age_sec < min_age_sec) return RotateResult::TooYoung;
    _rotate_requested.store(true);
    return RotateResult::Requested;
}

void MP4Recorder::flush() {
    if (_muxer) {
        _muxer->flush();
    }
}

bool MP4Recorder::inputFrame(const Frame::Ptr &frame, time_t ingest_wall) {
    _ingest_wall = ingest_wall;
    const bool ret = inputFrame(frame);
    if (_muxer && ingest_wall) _last_ingest_wall = ingest_wall; // 새 파일이 열렸다면 그 파일의 값
    _ingest_wall = 0; // 다음 일반 입력이 옛 수신 시각을 쓰지 않게
    return ret;
}

bool MP4Recorder::inputFrame(const Frame::Ptr &frame) {
    auto stamp_inc = _delta_stamp[frame->getTrackType()].relativeStamp(frame->pts(), false);
    // 파일을 연 뒤 수신 벽시계로 슬라이스 길이가 지났는지도 본다. DeltaStamp 는 300ms 넘는 간격을 직전 간격으로
    // 눌러서, 키프레임만 기록(RecordThinner, 1~2초 간격) 중엔 상대 시각이 거의 늘지 않아 파일이 끝없이 커졌다(결함 805).
    const time_t wall_now = _ingest_wall ? _ingest_wall : ::time(NULL);
    const bool wall_due = _muxer && wall_now - _info.start_time >= (time_t)_max_second;
    // 즉시 마감 요청(rotateRecord): 길이가 안 찼어도 다음 키프레임에서 닫는다. 키프레임에서만 바뀌므로 프레임을 잃지 않는다.
    const bool rotate_due = _muxer && _rotate_requested.load();
    if (rotate_due && (!_have_video || frame->keyFrame())) {
        InfoL << "[record-rotate] 요청에 따라 조각 마감: stream=" << _info.stream << " file=" << _info.file_name
              << " age_sec=" << (wall_now - _info.start_time);
    }
    // 암호화 키를 못 받아 조각을 건너뛰는 중이면 다음 조각 시각까지 다시 열지 않는다(프레임마다 키 API 를 두드리지 않게).
    const bool key_retry_wait = !_muxer && _key_failed && wall_now - _info.start_time < (time_t)_max_second;
    if (!key_retry_wait && (!_muxer || ((stamp_inc > int64_t(_max_second) * 1000 || wall_due || rotate_due) && (!_have_video || frame->keyFrame())))) {
        // 成立条件  [AUTO-TRANSLATED:8c9c6083]
        // Conditions for establishment
        // 1、_muxer为空  [AUTO-TRANSLATED:fa236097]
        // 1. _muxer is empty
        // 2、到了切片时间，并且只有音频  [AUTO-TRANSLATED:212e9d23]
        // 2. It's time to slice, and there is only audio
        // 3、到了切片时间，有视频并且遇到视频的关键帧  [AUTO-TRANSLATED:fa4a71ad]
        // 3. It's time to slice, there is video and a video keyframe is encountered
        createFile();
        for (auto &ref : _delta_stamp) {
            ref.reset();
        }
    }

    if (_muxer) {
        // 生成mp4文件  [AUTO-TRANSLATED:76a8d77c]
        // Generate mp4 file
        return _muxer->inputFrame(frame);
    }
    return false;
}

bool MP4Recorder::addTrack(const Track::Ptr &track) {
    // 保存所有的track，为创建MP4MuxerFile做准备  [AUTO-TRANSLATED:815c2486]
    // Save all tracks in preparation for creating MP4MuxerFile
    _tracks.emplace_back(track);
    if (track->getTrackType() == TrackVideo) {
        _have_video = true;
    }
    return true;
}

void MP4Recorder::resetTracks() {
    closeFile();
    _tracks.clear();
    _have_video = false;
}

} /* namespace mediakit */

#endif //ENABLE_MP4
