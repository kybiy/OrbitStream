#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "core/Log.h"
#include "host/CaptureEncodePipeline.h"
#include "host/StreamServer.h"
#include "platform/Win32.h"

namespace orbit::host {

class StreamingController {
public:
    explicit StreamingController(CaptureEncodeOptions options) : options_(std::move(options)) {}
    ~StreamingController() { Stop(); }

    StreamingController(const StreamingController&) = delete;
    StreamingController& operator=(const StreamingController&) = delete;

    void Start(StreamServer& server) {
        Stop();
        thread_ = std::jthread([this, &server](std::stop_token st) {
            platform::SetCurrentThreadName(L"orbit-capture-encode");
            platform::ComScope com;
            auto pipeline = CaptureEncodePipeline::Create(options_);
            if (!pipeline) {
                ORBIT_LOG_ERROR("host", "cannot start streaming: {}", pipeline.error().Describe());
                server.DisconnectClient();
                return;
            }
            std::shared_ptr<CaptureEncodePipeline> p(std::move(*pipeline));
            {
                std::lock_guard lock(mutex_);
                pipeline_ = p;
            }
            auto st2 = p->Run(st, [&server](encoder::EncodedFrame&& f) { server.OfferFrame(std::move(f)); });
            if (!st2) {
                ORBIT_LOG_ERROR("host", "streaming pipeline stopped: {}", st2.error().Describe());
                server.DisconnectClient();
            }
            std::lock_guard lock(mutex_);
            pipeline_.reset();
        });
    }

    void Stop() {
        if (thread_.joinable()) {
            thread_.request_stop();
            thread_.join();
        }
    }

    void RequestKeyframe() {
        std::lock_guard lock(mutex_);
        if (pipeline_) pipeline_->RequestKeyframe();
    }

    std::optional<PipelineStatsSnapshot> Stats() {
        std::shared_ptr<CaptureEncodePipeline> p;
        {
            std::lock_guard lock(mutex_);
            p = pipeline_;
        }
        if (!p) return std::nullopt;
        return p->Stats();
    }

private:
    CaptureEncodeOptions options_;
    std::mutex mutex_;
    std::shared_ptr<CaptureEncodePipeline> pipeline_;
    std::jthread thread_;
};

}  // namespace orbit::host
