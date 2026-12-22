// OrbitHwInfo: prints detected CPU, GPUs, displays and the hardware video
// encode/decode capabilities that the driver actually reports.
#include <cstdio>
#include <string>

#include "core/CommandLine.h"
#include "core/Log.h"
#include "diagnostics/HardwareInfo.h"
#include "platform/Win32.h"

int wmain(int argc, wchar_t** argv) {
    orbit::CommandLine cli;
    cli.Flag("json").Flag("no-encoder-probe").Flag("help");
    if (auto st = cli.Parse(orbit::CommandLine::FromWide(argc, argv)); !st || cli.Has("help")) {
        if (!st) std::fprintf(stderr, "error: %s\n", st.error().message.c_str());
        std::fprintf(stderr, "usage: OrbitHwInfo [--json] [--no-encoder-probe]\n");
        return st ? 0 : 2;
    }
    orbit::log::Configure(orbit::log::Level::Warn);
    orbit::platform::ComScope com;
    const auto report = orbit::diagnostics::DetectHardware(!cli.Has("no-encoder-probe"));
    const std::string text = cli.Has("json") ? orbit::diagnostics::ToJson(report) + "\n" : orbit::diagnostics::FormatReport(report);
    std::fwrite(text.data(), 1, text.size(), stdout);
    return 0;
}
