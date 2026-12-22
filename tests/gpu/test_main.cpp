#include <gtest/gtest.h>

#include "core/Log.h"
#include "platform/Win32.h"

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    orbit::log::Configure(orbit::log::Level::Warn);
    orbit::platform::ComScope com;  // Media Foundation needs COM
    return RUN_ALL_TESTS();
}
