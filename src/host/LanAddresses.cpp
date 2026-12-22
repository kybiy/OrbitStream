#include "host/LanAddresses.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>

#include <algorithm>
#include <cwctype>
#include <vector>

#include "platform/Win32.h"

#pragma comment(lib, "iphlpapi.lib")

namespace orbit::host {
namespace {

bool ContainsNoCase(std::wstring_view hay, std::wstring_view needle) {
    if (needle.size() > hay.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0; j < needle.size() && ok; ++j) {
            ok = std::towlower(hay[i + j]) == std::towlower(needle[j]);
        }
        if (ok) return true;
    }
    return false;
}

int Rank(const LanAddress& a) {
    int r = 0;
    switch (a.kind) {
        case AdapterKind::Ethernet: r = 0; break;
        case AdapterKind::WiFi: r = 1; break;
        case AdapterKind::Other: r = 2; break;
        case AdapterKind::Vpn: r = 4; break;
        case AdapterKind::Virtual: r = 6; break;
    }
    if (!a.hasGateway) r += 1;
    if (!IsPrivateIPv4(a.address)) r += 8;
    return r;
}

}  // namespace

AdapterKind ClassifyAdapter(std::wstring_view description, std::wstring_view friendlyName, unsigned ifType) {
    static constexpr std::wstring_view kVpn[] = {L"VPN",       L"TAP-",     L"WireGuard", L"Tailscale", L"ZeroTier", L"Hamachi",
                                                 L"Radmin",    L"OpenVPN",  L"Wintun",    L"NordLynx",  L"Fortinet", L"Cisco AnyConnect",
                                                 L"GlobalProtect", L"Mullvad", L"ProtonVPN"};
    static constexpr std::wstring_view kVirtual[] = {L"Hyper-V", L"vEthernet", L"VirtualBox", L"VMware", L"WSL",
                                                     L"Docker",  L"Loopback",  L"Npcap",      L"Virtual Adapter"};
    for (auto v : kVpn) {
        if (ContainsNoCase(description, v) || ContainsNoCase(friendlyName, v)) return AdapterKind::Vpn;
    }
    for (auto v : kVirtual) {
        if (ContainsNoCase(description, v) || ContainsNoCase(friendlyName, v)) return AdapterKind::Virtual;
    }
    if (ifType == 131 || ifType == 23) return AdapterKind::Vpn;  // tunnel / PPP
    if (ifType == 53) return AdapterKind::Virtual;
    if (ifType == 71) return AdapterKind::WiFi;
    if (ifType == 6) return AdapterKind::Ethernet;
    return AdapterKind::Other;
}

bool IsPrivateIPv4(std::string_view address) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    char tail = 0;
    const std::string s(address);
    if (sscanf_s(s.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail, 1u) != 4 || a > 255 || b > 255 || c > 255 || d > 255) {
        return false;
    }
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 100 && b >= 64 && b <= 127);
}

void SortLanAddresses(std::vector<LanAddress>& list) {
    std::stable_sort(list.begin(), list.end(), [](const LanAddress& x, const LanAddress& y) { return Rank(x) < Rank(y); });
}

std::vector<LanAddress> EnumerateLanAddresses() {
    std::vector<LanAddress> out;
    ULONG size = 16 * 1024;
    std::vector<std::uint8_t> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buf.resize(size);
        rc = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                                                 GAA_FLAG_INCLUDE_GATEWAYS,
                                    nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
            char text[INET_ADDRSTRLEN]{};
            if (!::inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text))) continue;
            const std::string_view ip(text);
            if (ip.starts_with("127.") || ip.starts_with("169.254.") || ip == "0.0.0.0") continue;
            LanAddress la;
            la.address = text;
            la.adapterName = a->FriendlyName ? a->FriendlyName : L"";
            la.description = a->Description ? a->Description : L"";
            la.kind = ClassifyAdapter(la.description, la.adapterName, a->IfType);
            la.hasGateway = a->FirstGatewayAddress != nullptr;
            out.push_back(std::move(la));
        }
    }
    SortLanAddresses(out);
    return out;
}

std::wstring_view AdapterKindName(AdapterKind k, bool pt) noexcept {
    switch (k) {
        case AdapterKind::Ethernet: return L"Ethernet";
        case AdapterKind::WiFi: return L"Wi-Fi";
        case AdapterKind::Vpn: return L"VPN";
        case AdapterKind::Virtual: return pt ? L"Virtual" : L"Virtual";
        default: return pt ? L"Outro" : L"Other";
    }
}

}  // namespace orbit::host

namespace orbit::host {

bool IsDottedIPv4(std::string_view text) {
    int parts = 0;
    std::size_t i = 0;
    while (i <= text.size()) {
        std::size_t j = i;
        unsigned v = 0;
        while (j < text.size() && text[j] >= '0' && text[j] <= '9' && j - i < 3) v = v * 10 + (text[j++] - '0');
        if (j == i || v > 255 || (j - i > 1 && text[i] == '0')) return false;
        ++parts;
        if (j == text.size()) break;
        if (text[j] != '.' || parts == 4) return false;
        i = j + 1;
        if (i == text.size()) return false;
    }
    return parts == 4;
}

bool IsRadminAdapter(const LanAddress& a) {
    return ContainsNoCase(a.description, L"Radmin") || ContainsNoCase(a.adapterName, L"Radmin");
}

AddressChoice ResolveAddressChoice(const std::vector<LanAddress>& list, std::string_view saved) {
    AddressChoice c;
    if (saved.starts_with('#')) {  // legacy index: meaningful only against the list as it is now
        unsigned n = 0;
        for (char ch : saved.substr(1)) n = ch >= '0' && ch <= '9' ? n * 10 + (ch - '0') : 9999;
        if (n < list.size()) c.address = list[n].address;
    } else {
        c.address = std::string(saved);
    }
    if (c.address.empty() && !list.empty()) c.address = list.front().address;
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (list[i].address == c.address) c.index = static_cast<int>(i);
    }
    return c;
}

}  // namespace orbit::host
