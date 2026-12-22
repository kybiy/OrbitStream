#include "diagnostics/GpuUsage.h"

#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <string_view>
#include <vector>

namespace orbit::diagnostics {

struct GpuUsageSampler::Impl {
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER counter = nullptr;
    bool primed = false;
    std::vector<std::byte> buffer;
};

GpuUsageSampler::GpuUsageSampler() : impl_(std::make_unique<Impl>()) {
    if (::PdhOpenQueryW(nullptr, 0, &impl_->query) != ERROR_SUCCESS) {
        impl_->query = nullptr;
        return;
    }
    // English counter path: works regardless of the Windows display language.
    if (::PdhAddEnglishCounterW(impl_->query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &impl_->counter) !=
        ERROR_SUCCESS) {
        ::PdhCloseQuery(impl_->query);
        impl_->query = nullptr;
    }
}

GpuUsageSampler::~GpuUsageSampler() {
    if (impl_->query) ::PdhCloseQuery(impl_->query);
}

GpuEngineUsage GpuUsageSampler::Sample() {
    GpuEngineUsage usage;
    if (!impl_->query) return usage;
    if (::PdhCollectQueryData(impl_->query) != ERROR_SUCCESS) return usage;
    if (!impl_->primed) {
        impl_->primed = true;
        return usage;  // rate counters need two samples
    }
    DWORD bytes = 0, count = 0;
    PDH_STATUS st = ::PdhGetFormattedCounterArrayW(impl_->counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
    if (st != PDH_MORE_DATA) return usage;
    impl_->buffer.resize(bytes);
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(impl_->buffer.data());
    st = ::PdhGetFormattedCounterArrayW(impl_->counter, PDH_FMT_DOUBLE, &bytes, &count, items);
    if (st != ERROR_SUCCESS) return usage;

    for (DWORD i = 0; i < count; ++i) {
        if (items[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && items[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
        const std::wstring_view name(items[i].szName);
        const double v = items[i].FmtValue.doubleValue;
        if (name.ends_with(L"engtype_3D")) usage.graphics3D += v;
        else if (name.ends_with(L"engtype_VideoEncode")) usage.videoEncode += v;
        else if (name.ends_with(L"engtype_VideoDecode")) usage.videoDecode += v;
        else if (name.ends_with(L"engtype_Copy")) usage.copy += v;
    }
    usage.graphics3D = std::min(usage.graphics3D, 100.0);
    usage.videoEncode = std::min(usage.videoEncode, 100.0);
    usage.videoDecode = std::min(usage.videoDecode, 100.0);
    usage.copy = std::min(usage.copy, 100.0);
    usage.available = true;
    return usage;
}

}  // namespace orbit::diagnostics
