// R9.0 Stage 3: the updater against a local HTTP server (127.0.0.1) and temporary folders. Never contacts GitHub, and the
// file swap only ever runs on sandbox folders with harmless text files named like the programs.
#include "LoopbackHarness.h"

#include <map>

#include "client/ClientSettings.h"
#include "core/Version.h"
#include "security/Crypto.h"
#include "update/AutoUpdater.h"

namespace orbit {
namespace {

using namespace orbit::testing;
using namespace orbit::update;
namespace fs = std::filesystem;

// GET only; path -> (status, body).
class MockHttp {
public:
    MockHttp() {
        s_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(s_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        int len = sizeof(a);
        ::getsockname(s_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        ::listen(s_, 8);
        th_ = std::jthread([this](std::stop_token st) {
            while (!st.stop_requested()) {
                fd_set rs;
                FD_ZERO(&rs);
                FD_SET(s_, &rs);
                timeval tv{0, 30'000};
                if (::select(0, &rs, nullptr, nullptr, &tv) <= 0) continue;
                const SOCKET c = ::accept(s_, nullptr, nullptr);
                if (c == INVALID_SOCKET) continue;
                std::string req;
                char buf[2048];
                while (req.find("\r\n\r\n") == std::string::npos) {
                    const int n = ::recv(c, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    req.append(buf, static_cast<std::size_t>(n));
                }
                const auto sp = req.find(' ', 4);
                const std::string path = req.size() > 4 && sp != std::string::npos ? req.substr(4, sp - 4) : "";
                std::string body = "none";
                int status = 404;
                {
                    std::lock_guard l(mu_);
                    ++hits_[path];
                    if (const auto it = files_.find(path); it != files_.end()) {
                        status = 200;
                        body = it->second;
                    }
                }
                std::string out = "HTTP/1.1 " + std::to_string(status) + " X\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
                for (std::size_t i = 0; i < out.size();) {
                    const int n = ::send(c, out.data() + i, static_cast<int>(std::min<std::size_t>(out.size() - i, 65536)), 0);
                    if (n <= 0) break;
                    i += static_cast<std::size_t>(n);
                }
                ::shutdown(c, SD_SEND);
                (void)::recv(c, buf, sizeof(buf), 0);
                ::closesocket(c);
            }
        });
    }
    ~MockHttp() {
        th_.request_stop();
        th_.join();
        ::closesocket(s_);
    }
    [[nodiscard]] std::string Url(const std::string& p) const { return "http://127.0.0.1:" + std::to_string(port_) + p; }
    void Put(const std::string& p, std::string body) {
        std::lock_guard l(mu_);
        files_[p] = std::move(body);
    }
    int Hits(const std::string& p) {
        std::lock_guard l(mu_);
        return hits_[p];
    }

private:
    SOCKET s_ = INVALID_SOCKET;
    int port_ = 0;
    std::mutex mu_;
    std::map<std::string, std::string> files_;
    std::map<std::string, int> hits_;
    std::jthread th_;
};

// ---- a tiny zip writer (stored entries), able to write names a normal tool refuses ----------------------------

std::uint32_t Crc(std::string_view d) {
    std::uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : d) {
        c ^= b;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
struct Item {
    std::string name, data;
    std::uint32_t attrs = 0;
    std::uint8_t madeBy = 0;
    std::string localName;  // "" = same
};
std::string Zip(const std::vector<Item>& items) {
    std::string out, dir;
    const auto p16 = [](std::string& s, std::uint32_t v) { s += static_cast<char>(v & 255); s += static_cast<char>((v >> 8) & 255); };
    const auto p32 = [&](std::string& s, std::uint32_t v) { p16(s, v & 0xFFFF); p16(s, v >> 16); };
    for (const auto& i : items) {
        const auto at = static_cast<std::uint32_t>(out.size());
        const std::string& ln = i.localName.empty() ? i.name : i.localName;
        const auto common = [&](std::string& s, std::size_t nameLen) {
            p16(s, 20); p16(s, 0); p16(s, 0); p16(s, 0); p16(s, 0x5821);
            p32(s, Crc(i.data)); p32(s, static_cast<std::uint32_t>(i.data.size())); p32(s, static_cast<std::uint32_t>(i.data.size()));
            p16(s, static_cast<std::uint32_t>(nameLen)); p16(s, 0);
        };
        p32(out, 0x04034b50);
        common(out, ln.size());
        out += ln + i.data;
        p32(dir, 0x02014b50);
        dir += static_cast<char>(20);
        dir += static_cast<char>(i.madeBy);
        common(dir, i.name.size());
        p16(dir, 0); p16(dir, 0); p16(dir, 0); p32(dir, i.attrs); p32(dir, at);
        dir += i.name;
    }
    const auto at = static_cast<std::uint32_t>(out.size());
    out += dir;
    p32(out, 0x06054b50);
    p16(out, 0); p16(out, 0);
    p16(out, static_cast<std::uint32_t>(items.size())); p16(out, static_cast<std::uint32_t>(items.size()));
    p32(out, static_cast<std::uint32_t>(dir.size())); p32(out, at); p16(out, 0);
    return out;
}
std::string Sha(std::string_view d) {
    const auto h = security::Sha256({reinterpret_cast<const std::uint8_t*>(d.data()), d.size()});
    std::string s;
    for (auto b : *h) s += std::format("{:02x}", b);
    return s;
}
void WriteText(const fs::path& p, std::string_view text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}
const std::vector<Item> kGood{{"OrbitStream-dev-r9.1/OrbitStreamHost.exe", "new host"},
                              {"OrbitStream-dev-r9.1/OrbitStreamClient.exe", "new client"},
                              {"OrbitStream-dev-r9.1/docs/novo.md", "doc"}};

struct Rig {
    net::WinsockScope wsa;
    DataDirSandbox sandbox;
    MockHttp http;
    fs::path updates, install;
    explicit Rig(const char* n) : sandbox(n) {
        updates = sandbox.dir / "data" / "updates";
        install = sandbox.dir / L"Programa com espaço";
        ::SetEnvironmentVariableW(L"ORBITSTREAM_DATA_DIR", (sandbox.dir / "data").wstring().c_str());
        WriteText(install / "OrbitStreamHost.exe", "old host");
        WriteText(install / "OrbitStreamClient.exe", "old client");
        WriteText(install / "minhas-notas.txt", "do usuario");
        WriteText(sandbox.dir / "data" / "host_settings.conf", "port = 1");
    }
    void Publish(const std::string& tag, const std::string& zip, std::string sums = {}) {
        const std::string name = "OrbitStream-dev-r9.1.zip";
        if (sums.empty()) sums = Sha(zip) + " *" + name + "\n";
        http.Put("/latest", R"({"url":"x","tag_name":")" + tag + R"(","draft":false,"prerelease":false,"author":{"id":1.5e3,"n":null},"assets":[)"
                 R"({"name":"SHA256SUMS.txt","size":90,"browser_download_url":")" + http.Url("/sums") + R"("},)"
                 R"({"name":")" + name + R"(","browser_download_url":")" + http.Url("/zip") + R"("}],"body":"Notas \u00e9 \"ok\"\r\n"})");
        http.Put("/sums", sums);
        http.Put("/zip", zip);
    }
    Outcome<fs::path> Stage() {
        auto r = FetchLatest(http.Url("/latest"));
        if (!r) return std::unexpected(r.error());
        return DownloadAndStage(*r, updates / r->label, "OrbitStreamHost.exe", {});
    }
    [[nodiscard]] bool Clean() const { return !fs::exists(updates / "R9.1"); }
};

DWORD WaitExit(Result<void*>& h) {
    if (!h) return 999;
    DWORD code = 998;
    if (::WaitForSingleObject(*h, 30'000) == WAIT_OBJECT_0) ::GetExitCodeProcess(*h, &code);
    ::CloseHandle(*h);
    return code;
}

TEST(R90Updater, VersionsAndLabels) {
    const Version r90{9, 0, 0, 0};
    for (const char* t : {"R9.0", "r9.0", "v9.0", "9.0", "v0.9.0", "0.9.0", "OrbitStream-dev-r9.0"}) EXPECT_EQ(ParseVersion(t), r90) << t;
    EXPECT_EQ(ParseVersion("v0.9.2"), (Version{9, 2, 0, 0}));
    EXPECT_LT(*ParseVersion("R8.1"), r90);
    EXPECT_LT(r90, *ParseVersion("R9.0.1"));
    EXPECT_LT(*ParseVersion("R9.2"), *ParseVersion("R9.10"));
    for (const char* t : {"", "latest", "R9.0-beta", "nightly-2026-12-22", "R9..0", "R9.", "R999999.0", "1.2.3.4.5"}) EXPECT_FALSE(ParseVersion(t)) << t;
    EXPECT_EQ(VersionLabel(r90), "R9.0");
    EXPECT_EQ(VersionLabel(Version{9, 0, 1, 0}), "R9.0.1");
    EXPECT_TRUE(ParseVersion(kBuildLabel));
}

TEST(R90Updater, FeedAddresses) {
    const std::string api = "https://api.github.com/repos/dono/repo/releases/latest";
    for (const char* s : {"dono/repo", "https://github.com/dono/repo", "https://github.com/dono/repo/releases/", "github.com/dono/repo.git"}) EXPECT_EQ(ResolveFeedUrl(s), api) << s;
    EXPECT_EQ(ResolveFeedUrl("https://exemplo.com/latest.json"), "https://exemplo.com/latest.json");
    for (const char* s : {"", "repo", "a/b/c", "../x", "http://exemplo.com/x", "ftp://a/b", "https://user:pw@host/x", "a b/c", "file:///c:/x", "http://127.0.0.1.evil.com/x"}) EXPECT_EQ(ResolveFeedUrl(s), "") << s;
    EXPECT_FALSE(ResolveFeedUrl("http://127.0.0.1:1234/x").empty());
}

TEST(R90Updater, VerifiedDownloadIsStagedAndProgressReported) {
    Rig r("r90-up1");
    r.Publish("R9.1", Zip(kGood));
    const auto rel = FetchLatest(r.http.Url("/latest"));
    ASSERT_TRUE(rel.has_value());
    EXPECT_EQ(rel->label, "R9.1");
    float last = 0;
    const auto pkg = DownloadAndStage(*rel, r.updates / "R9.1", "OrbitStreamHost.exe", {}, [&](float p) { last = p; });
    ASSERT_TRUE(pkg.has_value()) << static_cast<int>(pkg.error());
    EXPECT_FLOAT_EQ(last, 1.0f);
    EXPECT_EQ(ReadFile(*pkg / "OrbitStreamHost.exe"), "new host");
    EXPECT_EQ(ReadFile(*pkg / "docs" / "novo.md"), "doc");
    EXPECT_FALSE(fs::exists(r.updates / "R9.1" / "package.zip"));
    EXPECT_EQ(ReadFile(r.install / "OrbitStreamHost.exe"), "old host");  // nothing installed yet
}

TEST(R90Updater, TamperedOrIncompleteReleasesAreRefusedAndCleaned) {
    Rig r("r90-up2");
    const std::string good = Zip(kGood);
    std::string bad = good;
    bad[60] ^= 1;
    r.Publish("R9.1", bad, Sha(good) + " *OrbitStream-dev-r9.1.zip\n");
    EXPECT_EQ(r.Stage().error(), UpdateError::HashMismatch);
    EXPECT_TRUE(r.Clean());
    r.Publish("R9.1", good, std::string(64, 'a') + "  OrbitStream-dev-r9.1.zip\n");
    EXPECT_EQ(r.Stage().error(), UpdateError::HashMismatch);
    EXPECT_TRUE(r.Clean());
    const int zips = r.http.Hits("/zip");
    r.Publish("R9.1", good, Sha(good) + " *outro.zip\n");  // no hash for this file: not even downloaded
    EXPECT_EQ(r.Stage().error(), UpdateError::MissingAssets);
    EXPECT_EQ(r.http.Hits("/zip"), zips);
    EXPECT_TRUE(r.Clean());
    r.http.Put("/latest", R"({"tag_name":"R9.1","assets":[]})");
    EXPECT_EQ(r.Stage().error(), UpdateError::MissingAssets);
    r.http.Put("/latest", "<html>");
    EXPECT_EQ(r.Stage().error(), UpdateError::BadFeed);
    r.http.Put("/latest", std::string(5000, '['));
    EXPECT_EQ(r.Stage().error(), UpdateError::BadFeed);
    EXPECT_EQ(FetchLatest(r.http.Url("/nada")).error(), UpdateError::NoRelease);
    EXPECT_EQ(FetchLatest("").error(), UpdateError::NotConfigured);
    // An asset on plain http outside this PC is ignored.
    r.http.Put("/latest", R"({"tag_name":"R9.1","assets":[{"name":"OrbitStream.zip","browser_download_url":"http://exemplo.com/a.zip"}]})");
    EXPECT_TRUE(FetchLatest(r.http.Url("/latest"))->zipUrl.empty());
}

TEST(R90Updater, ZipSlipAndHostileNamesAreRefused) {
    Rig r("r90-up3");
    const Item exe{"OrbitStreamHost.exe", "x"};
    const std::vector<std::vector<Item>> hostile{
        {exe, {"../evil.exe", "x"}},         {exe, {"a/../../evil.exe", "x"}},     {exe, {"..\\evil.exe", "x"}},
        {exe, {"/evil.exe", "x"}},           {exe, {"C:/evil.exe", "x"}},          {exe, {"C:evil.exe", "x"}},
        {exe, {"\\\\srv\\share\\e", "x"}},   {exe, {"nul", "x"}},                  {exe, {"docs/COM1.txt", "x"}},
        {exe, {"evil.exe.", "x"}},           {exe, {"evil.exe:stream", "x"}},      {exe, {"orbitstreamhost.EXE", "x"}},
        {exe, {"link", "../../x", 0xA1FF0000u, 3}},                                {exe, {"ok.txt", "x", 0, 0, "../ev"}},
        {exe, {"ok.txt", "x", 0, 0, "..\\x.t"}},
    };
    for (std::size_t i = 0; i < hostile.size(); ++i) {
        r.Publish("R9.1", Zip(hostile[i]));
        const auto s = r.Stage();
        ASSERT_FALSE(s.has_value()) << i;
        EXPECT_EQ(s.error(), UpdateError::UnsafePackage) << i;
        EXPECT_TRUE(r.Clean()) << i;
    }
    EXPECT_FALSE(fs::exists(r.updates / "evil.exe"));
    EXPECT_FALSE(fs::exists(r.sandbox.dir / "evil.exe"));
    r.Publish("R9.1", Zip({{"leia.txt", "sem programa"}}));
    EXPECT_EQ(r.Stage().error(), UpdateError::UnsafePackage);
    r.Publish("R9.1", "not a zip, but long enough to look at");
    EXPECT_EQ(r.Stage().error(), UpdateError::UnsafePackage);
    EXPECT_TRUE(r.Clean());
}

TEST(R90Updater, SwapReplacesProgramsKeepsUserFilesAndBacksUp) {
    Rig r("r90-up4");
    r.Publish("v0.9.1", Zip(kGood));
    const auto pkg = r.Stage();
    ASSERT_TRUE(pkg.has_value());
    SwapPlan plan{*pkg, r.install, "OrbitStreamHost.exe", "R9.0", r.updates / "last_result.txt", 0, false};
    auto h = StartSwap(plan);
    ASSERT_EQ(WaitExit(h), 0u) << ReadFile(plan.resultFile);
    EXPECT_EQ(ReadFile(r.install / "OrbitStreamHost.exe"), "new host");
    EXPECT_EQ(ReadFile(r.install / "OrbitStreamClient.exe"), "new client");
    EXPECT_EQ(ReadFile(r.install / "docs" / "novo.md"), "doc");
    EXPECT_EQ(ReadFile(r.install / "minhas-notas.txt"), "do usuario");
    EXPECT_EQ(ReadFile(r.sandbox.dir / "data" / "host_settings.conf"), "port = 1");
    int backups = 0;
    for (const auto& d : fs::directory_iterator(r.install / ".backup")) {
        ++backups;
        EXPECT_EQ(ReadFile(d.path() / "OrbitStreamHost.exe"), "old host");
    }
    EXPECT_EQ(backups, 1);
    AutoUpdater u("R9.1", r.updates, r.install / "OrbitStreamHost.exe");
    EXPECT_EQ(u.TakeLastResult(), "ok");
    EXPECT_TRUE(r.Clean());
    EXPECT_EQ(u.TakeLastResult(), "");
    // Never onto the data folder.
    plan.target = r.sandbox.dir / "data";
    EXPECT_FALSE(StartSwap(plan).has_value());
}

TEST(R90Updater, HelperWaitsForTheApplicationAndStartsTheNewOne) {
    Rig r("r90-up7");
    auto items = kGood;
    items.push_back({"OrbitStream-dev-r9.1/app.cmd", "@echo novo> \"%~dp0iniciado.txt\"\r\n"});
    r.Publish("R9.1", Zip(items));
    WriteText(r.install / "app.cmd", "@echo antigo> \"%~dp0iniciado.txt\"\r\n");
    const auto pkg = r.Stage();
    ASSERT_TRUE(pkg.has_value());
    wchar_t cmd[] = L"ping.exe -n 3 127.0.0.1";  // stands for the application: closes by itself after about 2 s
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION app{};
    ASSERT_TRUE(::CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &app));
    auto h = StartSwap({*pkg, r.install, "app.cmd", "R9.0", r.updates / "last_result.txt", app.dwProcessId, true});
    ASSERT_TRUE(h.has_value());
    while (::WaitForSingleObject(app.hProcess, 50) == WAIT_TIMEOUT) EXPECT_EQ(ReadFile(r.install / "OrbitStreamHost.exe"), "old host");
    ::CloseHandle(app.hThread);
    ::CloseHandle(app.hProcess);
    EXPECT_EQ(WaitExit(h), 0u);
    EXPECT_TRUE(WaitFor([&] { return ReadFile(r.install / "iniciado.txt").starts_with("novo"); }, 5000));
    std::this_thread::sleep_for(200ms);  // the started script leaves the folder before the sandbox is removed
}

TEST(R90Updater, FailedSwapPutsEverythingBack) {
    Rig r("r90-up5");
    auto items = kGood;
    items.push_back({"OrbitStream-dev-r9.1/zz-trancado.dat", "novo"});  // copied last
    r.Publish("R9.1", Zip(items));
    WriteText(r.install / "zz-trancado.dat", "antigo");
    const auto pkg = r.Stage();
    ASSERT_TRUE(pkg.has_value());
    const HANDLE lock = ::CreateFileW((r.install / "zz-trancado.dat").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    auto h = StartSwap({*pkg, r.install, "OrbitStreamHost.exe", "R9.0", r.updates / "last_result.txt", 0, false});
    EXPECT_EQ(WaitExit(h), 1u);
    ::CloseHandle(lock);
    EXPECT_TRUE(ReadFile(r.updates / "last_result.txt").starts_with("rolled back"));
    EXPECT_EQ(ReadFile(r.install / "OrbitStreamHost.exe"), "old host");
    EXPECT_EQ(ReadFile(r.install / "OrbitStreamClient.exe"), "old client");
    EXPECT_EQ(ReadFile(r.install / "zz-trancado.dat"), "antigo");
    EXPECT_FALSE(fs::exists(r.install / "docs" / "novo.md"));
}

TEST(R90Updater, NothingIsDownloadedWithoutTheUsersClick) {
    Rig r("r90-up6");
    r.Publish("R9.1", Zip(kGood));
    AutoUpdater u("R9.0", r.updates, r.install / "OrbitStreamHost.exe");
    u.SetFeed(r.http.Url("/latest"));
    u.Install();  // nothing was found yet
    EXPECT_EQ(u.View().state, UpdateState::Idle);
    u.Check();
    ASSERT_TRUE(WaitFor([&] { return u.View().state == UpdateState::Available; }, 5000));
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(r.http.Hits("/zip"), 0);
    EXPECT_FALSE(u.SwapAndRestart().has_value());
    EXPECT_TRUE(r.Clean());
    u.Install();
    ASSERT_TRUE(WaitFor([&] { return u.View().state == UpdateState::Ready || u.View().state == UpdateState::Failed; }, 15000));
    EXPECT_EQ(u.View().state, UpdateState::Ready);

    AutoUpdater same("R9.1", r.updates, r.install / "OrbitStreamHost.exe");
    same.SetFeed(r.http.Url("/latest"));
    same.Check();
    EXPECT_TRUE(WaitFor([&] { return same.View().state == UpdateState::UpToDate; }, 5000));
    // Defaults: off, and remembered.
    client::ClientSettings s;
    EXPECT_FALSE(s.updateCheckOnStart);
    s.updateFeed = "dono/repo";
    s.updateCheckOnStart = true;
    EXPECT_EQ(client::ParseSettings(client::SerializeSettings(s)), s);
    HostConfig c;
    EXPECT_FALSE(c.updateCheckOnStart);
    ASSERT_TRUE(ApplyHostSetting(c, "update_feed_url", "dono/repo").has_value());
    EXPECT_EQ(c.updateFeed, "dono/repo");
}

}  // namespace
}  // namespace orbit
