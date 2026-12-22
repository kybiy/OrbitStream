#include <gtest/gtest.h>

#include "core/Log.h"

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    orbit::log::Configure(orbit::log::Level::Warn);
    return RUN_ALL_TESTS();
}
