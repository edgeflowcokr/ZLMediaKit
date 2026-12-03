#pragma once

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace mediakit {

// 스트림 소유자 밖에서 작업자 생존 여부를 추적한다. 소유자가 사라져도 마지막 쓰기와 파일 마감은 작업자가 맡는다.
class RecordDrainTracker {
public:
    using Stream = std::tuple<std::string, std::string, std::string>; // vhost, app, stream
    using Completion = std::weak_ptr<const std::atomic<long long>>;

    static RecordDrainTracker &instance() {
        static RecordDrainTracker tracker;
        return tracker;
    }

    void add(Stream stream, std::weak_ptr<const void> owner, Completion completion) {
        std::lock_guard<std::mutex> lock(_mutex);
        pruneFinished();
        _workers.push_back({std::move(stream), std::move(owner), std::move(completion)});
    }

    size_t pending(const Stream &stream) {
        std::lock_guard<std::mutex> lock(_mutex);
        pruneFinished();
        return std::count_if(_workers.begin(), _workers.end(), [&](const Entry &entry) {
            return entry.stream == stream;
        });
    }

private:
    struct Entry {
        Stream stream;
        std::weak_ptr<const void> owner;
        Completion completion;
    };

    void pruneFinished() {
        // 등록할 때도 정리해 조회를 하지 않는 설치에서도 목록 크기를 작업자 상한 수준으로 유지한다.
        _workers.erase(std::remove_if(_workers.begin(), _workers.end(), [](const Entry &entry) {
            // 오류로 작업자가 먼저 끝나도 소유자가 열린 녹화기를 붙들고 있을 수 있다.
            auto completion = entry.completion.lock();
            return entry.owner.expired() && (!completion || completion->load() != 0);
        }), _workers.end());
    }

    std::mutex _mutex;
    std::vector<Entry> _workers;
};

} // namespace mediakit
