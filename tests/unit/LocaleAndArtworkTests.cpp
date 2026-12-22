#include <gtest/gtest.h>

#include <windows.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

#include "core/Config.h"
#include "core/Locale.h"
#include "platform/ImageWic.h"
#include "renderer/LibraryLayout.h"

using namespace orbit;

TEST(Locale, ParsesAndTranslatesEveryStringInBothLanguages) {
    EXPECT_EQ(ParseLanguage("en"), Language::English);
    EXPECT_EQ(ParseLanguage("EN-US"), Language::English);
    EXPECT_EQ(ParseLanguage("pt-BR"), Language::PortugueseBr);
    EXPECT_EQ(ParseLanguage("pt"), Language::PortugueseBr);
    EXPECT_FALSE(ParseLanguage("fr").has_value());
    EXPECT_EQ(LanguageCode(Language::English), "en");
    EXPECT_EQ(LanguageCode(Language::PortugueseBr), "pt-BR");

    HostConfig hc;
    EXPECT_TRUE(ApplyHostSetting(hc, "lang", "pt-BR").has_value());
    EXPECT_EQ(hc.language, Language::PortugueseBr);
    ClientConfig cc;
    EXPECT_TRUE(ApplyClientSetting(cc, "language", "en").has_value());
    EXPECT_EQ(cc.language, Language::English);

    const std::size_t count = static_cast<std::size_t>(StrId::Count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto id = static_cast<StrId>(i);
        EXPECT_FALSE(Tr(id, Language::English).empty()) << "missing EN string for id=" << i;
        EXPECT_FALSE(Tr(id, Language::PortugueseBr).empty()) << "missing PT-BR string for id=" << i;
        EXPECT_FALSE(TrW(id, Language::English).empty());
        EXPECT_FALSE(TrW(id, Language::PortugueseBr).empty());
    }
}

TEST(ArtworkWic, NormalizesOversizedBmpToValidPngWithinLimitAndRejectsCorrupt) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / L"orbit_wic_test";
    std::error_code ec;
    fs::create_directories(dir, ec);

    // Create an uncompressed 512x512 24-bit noisy BMP (> 750 KiB) so scaling + PNG compression
    // must reduce it cleanly below 64 KiB.
    const fs::path bmpPath = dir / L"cover.bmp";
    constexpr int w = 512, h = 512;
    const int rowStride = w * 3;
    const std::uint32_t pixelBytes = static_cast<std::uint32_t>(rowStride * h);
    const std::uint32_t fileBytes = 54 + pixelBytes;

    std::vector<std::uint8_t> bmp(fileBytes, 0);
    bmp[0] = 'B';
    bmp[1] = 'M';
    auto write32 = [&](std::size_t off, std::uint32_t v) {
        bmp[off + 0] = static_cast<std::uint8_t>(v & 0xFF);
        bmp[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        bmp[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
        bmp[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    };
    write32(2, fileBytes);
    write32(10, 54);
    write32(14, 40);
    write32(18, static_cast<std::uint32_t>(w));
    write32(22, static_cast<std::uint32_t>(h));
    bmp[26] = 1;
    bmp[28] = 24;
    write32(34, pixelBytes);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t p = 54 + static_cast<std::size_t>(y * w + x) * 3;
            bmp[p + 0] = static_cast<std::uint8_t>((x * 3 + y * 5) & 0xFF);
            bmp[p + 1] = static_cast<std::uint8_t>((x * 7 + y * 11) & 0xFF);
            bmp[p + 2] = static_cast<std::uint8_t>((x ^ y) & 0xFF);
        }
    }
    {
        std::ofstream out(bmpPath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
    }

    auto png = platform::LoadAndNormalizeCoverPng(bmpPath, 64 * 1024);
    ASSERT_TRUE(png.has_value()) << png.error().Describe();
    EXPECT_LE(png->size(), 64u * 1024u);
    ASSERT_GE(png->size(), 8u);
    static constexpr std::array<std::uint8_t, 8> kPngSig{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    EXPECT_TRUE(std::equal(kPngSig.begin(), kPngSig.end(), png->begin()));

    const fs::path badPath = dir / L"corrupt.png";
    {
        std::ofstream out(badPath, std::ios::binary);
        out << "not a valid image";
    }
    EXPECT_FALSE(platform::LoadAndNormalizeCoverPng(badPath, 64 * 1024).has_value());

    fs::remove_all(dir, ec);
}

TEST(LibraryLayout, ComputesResponsiveGridAndDetectsCardAndPlayButtonHits) {
    const auto grid = renderer::ComputeLibraryGrid(1280, 720, 6);
    ASSERT_EQ(grid.cards.size(), 6u);
    EXPECT_GE(grid.columns, 3);
    for (const auto& c : grid.cards) {
        EXPECT_GT(c.w, 150.0f);
        EXPECT_GT(c.h, 200.0f);
        EXPECT_GT(c.playW, 100.0f);
        EXPECT_GE(c.playY, c.titleY);
    }

    const auto& card1 = grid.cards[1];
    const auto missHit = renderer::HitTestLibraryGrid(grid, 2.0f, 2.0f);
    EXPECT_EQ(missHit.cardIndex, -1);
    EXPECT_FALSE(missHit.onPlayButton);

    const auto cardHit = renderer::HitTestLibraryGrid(grid, card1.coverX + 10.0f, card1.coverY + 10.0f);
    EXPECT_EQ(cardHit.cardIndex, 1);
    EXPECT_FALSE(cardHit.onPlayButton);

    const auto playHit = renderer::HitTestLibraryGrid(grid, card1.playX + 10.0f, card1.playY + 10.0f);
    EXPECT_EQ(playHit.cardIndex, 1);
    EXPECT_TRUE(playHit.onPlayButton);
}
