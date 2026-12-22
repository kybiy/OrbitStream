#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace orbit::host {

// Local IPv4 addresses a client on the same network could use to reach this host. Used only
// to build the pairing invitation; nothing is opened, forwarded or exposed by enumerating them.
enum class AdapterKind : std::uint8_t { Ethernet, WiFi, Vpn, Virtual, Other };

struct LanAddress {
    std::string address;       // dotted IPv4
    std::wstring adapterName;  // e.g. "Ethernet", "Wi-Fi"
    std::wstring description;  // driver description
    AdapterKind kind = AdapterKind::Other;
    bool hasGateway = false;   // the adapter has a default gateway (the usual home LAN)
};

// Pure classifier (unit tested). `ifType` is IF_TYPE_* from iptypes.h (6 Ethernet, 71 Wi-Fi,
// 53 PROP_VIRTUAL, 131 TUNNEL, 23 PPP).
[[nodiscard]] AdapterKind ClassifyAdapter(std::wstring_view description, std::wstring_view friendlyName, unsigned ifType);
// RFC 1918 private ranges (10/8, 172.16/12, 192.168/16) and CGNAT 100.64/10 (used by some VPNs).
[[nodiscard]] bool IsPrivateIPv4(std::string_view address);
// Most useful first: physical adapters with a gateway, then other physical, VPN, virtual.
void SortLanAddresses(std::vector<LanAddress>& list);
// Operational, non-loopback, non-link-local IPv4 addresses of this computer.
[[nodiscard]] std::vector<LanAddress> EnumerateLanAddresses();
[[nodiscard]] std::wstring_view AdapterKindName(AdapterKind k, bool portuguese) noexcept;

// R4.2 ----------------------------------------------------------------------------------------
// Strict dotted-quad IPv4 ("198.51.100.131"); no hostnames, no leading zeros games.
[[nodiscard]] bool IsDottedIPv4(std::string_view text);
// The Radmin VPN virtual adapter (by its driver description / name, never by the address: 26.x.x.x
// is not a private range and is not trusted because of its number).
[[nodiscard]] bool IsRadminAdapter(const LanAddress& a);
// Which address the user chose for LAN/VPN access. `saved` is the stored IP, "#n" (legacy list
// index from R4/R4.1) or empty (nothing chosen yet: the best-ranked address is suggested).
struct AddressChoice {
    std::string address;  // the address to bind and to put in the invitation
    int index = -1;       // position in `list`, -1 when that address is not on any adapter that is up
};
[[nodiscard]] AddressChoice ResolveAddressChoice(const std::vector<LanAddress>& list, std::string_view saved);

}  // namespace orbit::host
