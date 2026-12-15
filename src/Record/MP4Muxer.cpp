/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#if defined(ENABLE_MP4)

#include <limits>

#include <atomic>

#include "MP4Muxer.h"
#include "RecordCrypto.h"
#include "Common/config.h"
#include "Util/File.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

static constexpr int kMaxMovVideoDimension = (std::numeric_limits<int>::max)() >> 16;

static bool isMovVideoDimensionSafe(int width, int height) {
    // libmov 将有符号 int 类型的视频宽高左移 16 位写入 16.16 定点数字段，超出此范围会触发未定义行为。
    // libmov shifts signed int video dimensions left by 16 for a 16.16 fixed-point field; values outside this range cause undefined behavior.
    return width >= 0 && height >= 0 &&
           width <= kMaxMovVideoDimension && height <= kMaxMovVideoDimension;
}

MP4Muxer::~MP4Muxer() {
    try {
        closeMP4();
    } catch (std::exception &e) {
        WarnL << e.what();
    }
}

struct MP4Muxer::Encryption {
    recordcrypto::KeyMaterial key;
    recordcrypto::SidecarWriter sidecar;
    std::vector<recordcrypto::Range> ranges; // 샘플마다 재사용
    bool failed = false;   // 사이드카 쓰기 실패 → 이 조각의 남은 영상 샘플을 버린다
    uint64_t dropped = 0;  // 버린 영상 샘플 수(마감 때 한 번 보고)
    uint64_t encrypted = 0; // 암호화한 구간 수
};

void MP4Muxer::openMP4(const string &file) {
    // resetTracks 의 같은 파일 다시 열기는 문맥을 유지하고, 다른 파일이면 게시 경로만 비운다.
    openMP4(file, _app, _stream, file == _file_name ? _published_path : string());
}

void MP4Muxer::openMP4(const string &file, const string &app, const string &stream, const string &published_path) {
    closeMP4();
    _file_name = file;
    _app = app;
    _stream = stream;
    _published_path = published_path;

    GET_CONFIG(bool, recordEncrypt, Record::kEncrypt);
    std::shared_ptr<Encryption> enc;
    if (recordEncrypt) {
        const auto &key_path = published_path.empty() ? file : published_path;
        if (!recordcrypto::available()) {
            ErrorL << "[record-encrypt-unavailable] OpenSSL 없이 빌드되어 녹화 암호화를 할 수 없어 조각을 녹화하지 않음(평문 저장 금지) path=" << key_path;
            throw recordcrypto::KeyUnavailable("record encryption unavailable (built without OpenSSL)");
        }
        enc = std::make_shared<Encryption>();
        string err;
        if (!recordcrypto::requestDataKey(app, stream, key_path, enc->key, err)) {
            ErrorL << "[record-encrypt-key-failed] 키를 받지 못해 이 조각을 녹화하지 않음(평문 저장 금지, 다음 조각에서 재시도) app=" << app
                   << " stream=" << stream << " path=" << key_path << " 사유=" << err;
            throw recordcrypto::KeyUnavailable("record encryption key unavailable: " + err);
        }
        if (!enc->sidecar.open(recordcrypto::sidecarPath(file), enc->key.key_id, enc->key.wrapped, err)) {
            ErrorL << "[record-encrypt-sidecar-failed] 사이드카를 만들지 못해 이 조각을 녹화하지 않음 path=" << file << " 사유=" << err;
            throw recordcrypto::KeyUnavailable("record encryption sidecar unavailable: " + err);
        }
    }

    _mp4_file = std::make_shared<MP4FileDisk>();
    try {
        _mp4_file->openFile(_file_name.data(), "wb+");
    } catch (...) {
        _mp4_file = nullptr;
        if (enc) {
            // mp4 가 없으면 사이드카도 남기지 않는다.
            enc->sidecar.close();
            File::delete_file(recordcrypto::sidecarPath(file), false, false);
        }
        throw;
    }
    _encrypt = std::move(enc);
}

MP4FileIO::Writer MP4Muxer::createWriter() {
    GET_CONFIG(bool, mp4FastStart, Record::kFastStart);
    GET_CONFIG(bool, recordEnableFmp4, Record::kEnableFmp4);
    if (_encrypt) {
        // 암호화 구간 오프셋은 mov_writer_write 가 샘플을 쓰는 위치(파일 끝 순차 쓰기)다. faststart(마감 때 mdat 이동)·
        // fmp4(moof 단위 지연 쓰기)는 오프셋이 달라지므로 암호화 조각에서는 쓰지 않는다.
        if (mp4FastStart || recordEnableFmp4) {
            static std::atomic_flag warned = ATOMIC_FLAG_INIT;
            if (!warned.test_and_set()) {
                WarnL << "[record-encrypt] 암호화 녹화는 fastStart·enableFmp4 를 무시하고 일반 mp4 로 쓴다 fastStart=" << mp4FastStart
                      << " enableFmp4=" << recordEnableFmp4 << " 경고=프로세스당1회";
            }
        }
        return _mp4_file->createWriter(0, false);
    }
    return _mp4_file->createWriter(mp4FastStart ? MOV_FLAG_FASTSTART : 0, recordEnableFmp4);
}

bool MP4Muxer::beforeWriteVideoSample(CodecId codec, const Buffer::Ptr &buffer) {
    if (!_encrypt) {
        return true;
    }
    auto &enc = *_encrypt;
    if (enc.failed || !_mp4_file) {
        ++enc.dropped;
        return false;
    }
    const int64_t base = _mp4_file->position();
    string err;
    enc.ranges.clear();
    if (base < 0) {
        err = "파일 위치 조회 실패";
    } else if (recordcrypto::encryptSample(codec, enc.key.dek, reinterpret_cast<uint8_t *>(buffer->data()), buffer->size(), (uint64_t)base, enc.ranges, err)) {
        if (enc.ranges.empty()) {
            return true; // IDR/IRAP 없음(P/B 등) — 평문 그대로
        }
        if (enc.sidecar.append(enc.ranges, err)) {
            enc.encrypted += enc.ranges.size();
            return true;
        }
        // 구간 기록 없이 암호문을 쓰면 복호할 수 없다. 이 조각의 남은 영상은 버리고 다음 조각에서 새로 시작한다.
        enc.failed = true;
        ErrorL << "[record-encrypt-sidecar-failed] 사이드카 기록 실패 — 이 조각의 남은 영상 샘플을 버림 path=" << _file_name << " 사유=" << err;
        ++enc.dropped;
        return false;
    }
    if (!enc.dropped) {
        // 샘플 단위 오류는 조각마다 첫 건만 남기고 마감 때 누계를 보고한다.
        WarnL << "[record-encrypt-sample-dropped] 영상 샘플 암호화 실패 — 샘플을 쓰지 않음 path=" << _file_name << " 사유=" << err;
    }
    ++enc.dropped;
    return false;
}

void MP4Muxer::finishEncryption() {
    if (!_encrypt) {
        return;
    }
    auto enc = std::move(_encrypt);
    _encrypt = nullptr;
    string hmac, err;
    if (!recordcrypto::hmacSha256File(enc->key.dek, _file_name, hmac, err)) {
        ErrorL << "[record-encrypt-hmac-failed] 조각 HMAC 계산 실패(끝 줄 없이 닫음 — 복호는 가능, 무결성 검증 불가) path=" << _file_name << " 사유=" << err;
    } else if (!enc->sidecar.finish(hmac, err)) {
        ErrorL << "[record-encrypt-sidecar-failed] 사이드카 끝 줄 기록 실패 path=" << _file_name << " 사유=" << err;
    }
    enc->sidecar.close();
    if (enc->dropped) {
        WarnL << "[record-encrypt-sample-dropped] 조각 마감: 버린 영상 샘플=" << enc->dropped << " 암호화 구간=" << enc->encrypted << " path=" << _file_name;
    }
    recordcrypto::wipe(enc->key.dek);
}

void MP4Muxer::closeMP4() {
    MP4MuxerInterface::resetTracks();
    _mp4_file = nullptr;
    // mp4 를 완전히 닫은 뒤(moov 기록 포함) 파일 전체 HMAC 을 사이드카 끝 줄로 남긴다.
    finishEncryption();
}

void MP4Muxer::resetTracks() {
    MP4MuxerInterface::resetTracks();
    openMP4(_file_name);
}

/////////////////////////////////////////// MP4MuxerInterface /////////////////////////////////////////////

void MP4MuxerInterface::saveSegment() {
    mp4_writer_save_segment(_mov_writter.get());
}

void MP4MuxerInterface::initSegment() {
    mp4_writer_init_segment(_mov_writter.get());
}

bool MP4MuxerInterface::haveVideo() const {
    return _have_video;
}

uint64_t MP4MuxerInterface::getDuration() const {
    uint64_t ret = 0;
    for (auto &pr : _tracks) {
        if (pr.second.stamp.getRelativeStamp() > (int64_t)ret) {
            ret = pr.second.stamp.getRelativeStamp();
        }
    }
    return ret;
}

void MP4MuxerInterface::resetTracks() {
    for (const auto &item : _tracks) {
        if (item.second.h264_stamp_corrections) {
            InfoL << "H264 MP4 duplicate decode-stamp corrections: track=" << item.second.track_id
                  << ", pictures=" << item.second.h264_stamp_corrections;
        }
    }
    _started = false;
    _have_video = false;
    _mov_writter = nullptr;
    _tracks.clear();
}

void MP4MuxerInterface::flush() {
    for (auto &pr : _tracks) {
        pr.second.merger.flush();
    }
}

bool MP4MuxerInterface::inputFrame(const Frame::Ptr &frame) {
    auto it = _tracks.find(frame->getIndex());
    if (it == _tracks.end()) {
        if (_live_diagnostic) ++_live_diagnostic->missing_track;
        // 该Track不存在或初始化失败  [AUTO-TRANSLATED:316597dc]
        // This Track does not exist or initialization failed
        return false;
    }

    if (!_started) {
        // 该逻辑确保含有视频时，第一帧为关键帧  [AUTO-TRANSLATED:04f177fb]
        // This logic ensures that the first frame is a keyframe when there is video
        if (_have_video && !frame->keyFrame()) {
            if (_live_diagnostic) ++_live_diagnostic->waiting_key;
            // 含有视频，但是不是关键帧，那么前面的帧丢弃  [AUTO-TRANSLATED:5f0ba99e]
            // Contains video, but not a keyframe, then the previous frames are discarded
            return false;
        }
        // 开始写文件  [AUTO-TRANSLATED:bc3f11e2]
        // Start writing the file
        _started = true;
    }

    // fmp4封装超过一定I帧间隔，强制刷新segment，防止内存上涨  [AUTO-TRANSLATED:0be6ef15]
    // fmp4 encapsulation exceeds a certain I-frame interval, force refresh segment to prevent memory increase
    if (frame->getTrackType() == TrackVideo && _mov_writter->fmp4
        && !singleH264SampleLookahead(frame->getCodecId())) {
        if (frame->keyFrame()) {
            _non_iframe_video_count = 0;
        } else {
            _non_iframe_video_count++;
        }

        if (_non_iframe_video_count > 200) {
            saveSegment();
            _non_iframe_video_count = 0;
        }
    }

    // mp4文件时间戳需要从0开始  [AUTO-TRANSLATED:c963b841]
    // The mp4 file timestamp needs to start from 0
    auto &track = it->second;
    switch (frame->getCodecId()) {
        case CodecH264:
        case CodecH265: {
            // 这里的代码逻辑是让SPS、PPS、IDR这些时间戳相同的帧打包到一起当做一个帧处理，  [AUTO-TRANSLATED:edf57c32]
            // The code logic here is to package frames with the same timestamp, such as SPS, PPS, and IDR, as one frame,
            const bool h264 = frame->getCodecId() == CodecH264;
            const bool lookahead = singleH264SampleLookahead(frame->getCodecId());
            track.merger.inputFrame(frame, [this, &track, h264, lookahead](uint64_t dts, uint64_t pts, const Buffer::Ptr &buffer, bool have_idr) {
                if (_live_diagnostic) ++_live_diagnostic->merged;
                int64_t dts_out, pts_out;
                track.stamp.revise(dts, pts, dts_out, pts_out);
                if (h264) {
                    const auto original_dts = dts_out;
                    if (!track.h264_sample_stamp.revise(dts_out, pts_out)) {
                        if (_live_diagnostic) ++_live_diagnostic->stamp_rejected;
                        if (!track.h264_stamp_failure_logged) {
                            WarnL << "H264 MP4 sample timestamp cannot advance safely: track=" << track.track_id;
                            track.h264_stamp_failure_logged = true;
                        }
                        return;
                    }
                    if (dts_out != original_dts) {
                        if (!track.h264_stamp_corrections) {
                            WarnL << "H264 MP4 pictures share a decode timestamp; preserve distinct samples: track="
                                  << track.track_id << ", first_delta_ms=" << dts_out - original_dts;
                        }
                        if (track.h264_stamp_corrections != (std::numeric_limits<uint64_t>::max)()) {
                            ++track.h264_stamp_corrections;
                        }
                    }
                }
                // fmp4_writer_write updates the previous sample's terminal
                // duration from this next DTS before FORCE flushes it. Flushing
                // in inputFrame before this call instead guessed that duration
                // from the preceding interval, making holes/overlaps at every
                // change in cadence even when all sample bytes were intact.
                // 녹화 암호화: IDR/IRAP 페이로드를 제자리 암호화하고 구간을 사이드카에 남긴다. 실패면 이 샘플을 쓰지 않는다.
                if (!beforeWriteVideoSample(h264 ? CodecH264 : CodecH265, buffer)) {
                    return;
                }
                const auto flags = (have_idr ? MOV_AV_FLAG_KEYFREAME : 0)
                    | (lookahead ? MOV_AV_FLAG_SEGMENT_FORCE : 0);
                const auto write_result=mp4_writer_write(_mov_writter.get(), track.track_id, buffer->data(), buffer->size(), pts_out, dts_out, flags);
                // 기존 쓰기/반환 동작은 유지하고 라이브 진단에만 실패 누계를 남긴다.
                if (_live_diagnostic && write_result!=0) ++_live_diagnostic->writer_failed;
                if (lookahead) onLookaheadSampleMuxed(uint64_t(dts_out), have_idr);
            });
            break;
        }

        default: {
            int64_t dts_out, pts_out;
            track.stamp.revise(frame->dts(), frame->pts(), dts_out, pts_out);
            mp4_writer_write(_mov_writter.get(), track.track_id, frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize(), pts_out, dts_out, frame->keyFrame() ? MOV_AV_FLAG_KEYFREAME : 0);
            break;
        }
    }
    return true;
}

void MP4MuxerInterface::stampSync() {
    Stamp *first = nullptr;
    for (auto &pr : _tracks) {
        if (!first) {
            first = &pr.second.stamp;
        } else {
            pr.second.stamp.syncTo(*first);
        }
    }
}

bool MP4MuxerInterface::addTrack(const Track::Ptr &track) {
    if (!_mov_writter) {
        _mov_writter = createWriter();
    }
    auto mp4_object = getMovIdByCodec(track->getCodecId());
    if (mp4_object == MOV_OBJECT_NONE) {
        WarnL << "Unsupported codec: " << track->getCodecName();
        return false;
    }

    if (!track->ready()) {
        WarnL << "Track " << track->getCodecName() << " unready";
        return false;
    }

    track->update();

    auto extra = track->getExtraData();
    auto extra_data = extra ? extra->data() : nullptr;
    auto extra_size = extra ? extra->size() : 0;
    if (track->getTrackType() == TrackVideo) {
        auto video_track = dynamic_pointer_cast<VideoTrack>(track);
        CHECK(video_track);
        auto width = video_track->getVideoWidth();
        auto height = video_track->getVideoHeight();
        if (!isMovVideoDimensionSafe(width, height)) {
            WarnL << "Unsafe MP4 video dimensions: " << width << "x" << height
                  << ", safe range for each dimension: [0, " << kMaxMovVideoDimension << "]";
            return false;
        }
        auto track_id = mp4_writer_add_video(_mov_writter.get(), mp4_object, width, height, extra_data, extra_size);
        if (track_id < 0) {
            WarnL << "mp4_writer_add_video failed: " << video_track->getCodecName();
            return false;
        }
        _tracks[track->getIndex()].track_id = track_id;
        _have_video = true;
        _non_iframe_video_count = 0;
    } else if (track->getTrackType() == TrackAudio) {
        auto audio_track = dynamic_pointer_cast<AudioTrack>(track);
        CHECK(audio_track);
        auto track_id = mp4_writer_add_audio(_mov_writter.get(), mp4_object, audio_track->getAudioChannel(), audio_track->getAudioSampleBit() * audio_track->getAudioChannel(), audio_track->getAudioSampleRate(), extra_data, extra_size);
        if (track_id < 0) {
            WarnL << "mp4_writer_add_audio failed: " << audio_track->getCodecName();
            return false;
        }
        _tracks[track->getIndex()].track_id = track_id;
    }

    // 尝试音视频同步  [AUTO-TRANSLATED:5f8b8040]
    // Try audio and video synchronization
    stampSync();
    return true;
}

/////////////////////////////////////////// MP4MuxerMemory /////////////////////////////////////////////

MP4MuxerMemory::MP4MuxerMemory() {
    _memory_file = std::make_shared<MP4FileMemory>();
}

MP4FileIO::Writer MP4MuxerMemory::createWriter() {
    return _memory_file->createWriter(MOV_FLAG_SEGMENT, true);
}

const string &MP4MuxerMemory::getInitSegment() {
    if (_init_segment.empty()) {
        initSegment();
        saveSegment();
        _init_segment = _memory_file->getAndClearMemory();
    }
    return _init_segment;
}

void MP4MuxerMemory::resetTracks() {
    MP4MuxerInterface::resetTracks();
    _memory_file = std::make_shared<MP4FileMemory>();
    _init_segment.clear();
    _key_frame = false;
    _last_dst = 0;
}

bool MP4MuxerMemory::inputFrame(const Frame::Ptr &frame) {
    if (_init_segment.empty()) {
        if (_live_diagnostic) ++_live_diagnostic->no_init;
        // 尚未生成init segment  [AUTO-TRANSLATED:b4baa65f]
        // Init segment has not been generated yet
        return false;
    }

    if (singleH264SampleLookahead(frame->getCodecId())) {
        return MP4MuxerInterface::inputFrame(frame);
    }

    // flush切片  [AUTO-TRANSLATED:c4358dce]
    // Flush segment
    saveSegment();

    auto data = _memory_file->getAndClearMemory();
    if (!data.empty()) {
        // 输出切片数据  [AUTO-TRANSLATED:4bc994c9]
        // Output segment data
        onSegmentData(std::move(data), _last_dst, _key_frame);
        _key_frame = false;
    }

    // only audio all frame is key frame
    if (frame->keyFrame() || !haveVideo()) {
        _key_frame = true;
    }
    if (frame->getTrackType() == TrackVideo || !haveVideo()) {
        _last_dst = frame->dts();
    }
    return MP4MuxerInterface::inputFrame(frame);
}

void MP4MuxerMemory::onLookaheadSampleMuxed(uint64_t dts, bool key_frame) {
    // The completed segment belongs to the previous merged picture, not the
    // newly queued one. Preserve that picture's GOP marker and timestamp.
    auto data = _memory_file->getAndClearMemory();
    if (!data.empty()) onSegmentData(std::move(data), _last_dst, _key_frame);
    else if (_live_diagnostic) ++_live_diagnostic->empty_output;
    _last_dst = dts;
    _key_frame = key_frame;
}

} // namespace mediakit
#endif // defined(ENABLE_MP4)
