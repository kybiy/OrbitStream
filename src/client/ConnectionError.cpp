#include "client/ConnectionError.h"

#include <format>

#include "client/ClientShell.h"
#include "network/Protocol.h"

namespace orbit::client {
namespace {

constexpr long kWsaTimedOut = 10060, kWsaRefused = 10061, kWsaHostUnreach = 10065, kWsaNetUnreach = 10051, kWsaReset = 10054,
               kWsaAborted = 10053, kWsaNetDown = 10050;

}  // namespace

ConnError ClassifyTcpError(const Error& e) {
    ConnError r;
    r.stage = ConnStage::Tcp;
    r.systemCode = e.native;
    r.technical = e.message;
    if (e.code == ErrorCode::InvalidArgument || e.code == ErrorCode::PermissionDenied) {
        r.stage = ConnStage::Input;
        r.kind = ConnFailure::InvalidAddress;
    } else if (e.code == ErrorCode::Timeout || e.native == kWsaTimedOut) {
        r.kind = ConnFailure::Timeout;
        if (!r.systemCode) r.systemCode = kWsaTimedOut;
    } else if (e.native == kWsaRefused) {
        r.kind = ConnFailure::Refused;
    } else if (e.native == kWsaHostUnreach || e.native == kWsaNetUnreach || e.native == kWsaNetDown) {
        r.kind = ConnFailure::Unreachable;
    } else {
        r.kind = ConnFailure::Other;
    }
    return r;
}

ConnError ClassifyTlsError(const Error& e) {
    ConnError r;
    r.stage = ConnStage::Tls;
    r.systemCode = e.native;
    r.technical = e.message;
    r.kind = (e.native == kWsaReset || e.native == kWsaAborted || e.code == ErrorCode::Closed) ? ConnFailure::TlsFailed
             : e.code == ErrorCode::Timeout                                                    ? ConnFailure::Timeout
                                                                                               : ConnFailure::TlsFailed;
    return r;
}

ConnError ClassifyHandshakeError(const Error& e) {
    ConnError r;
    r.stage = ConnStage::Authentication;
    r.systemCode = e.native;
    r.technical = e.message;
    if (net::IsAuthNative(e.native)) {
        switch (static_cast<net::AuthStatus>(e.native - net::kAuthNativeBase)) {
            case net::AuthStatus::Denied: r.kind = e.code == ErrorCode::NotFound ? ConnFailure::DeviceNotPaired : ConnFailure::WrongCode; break;
            case net::AuthStatus::LockedOut: r.kind = ConnFailure::LockedOut; break;
            case net::AuthStatus::ConsentRefused: r.kind = ConnFailure::ConsentRefused; break;
            case net::AuthStatus::Busy: r.kind = ConnFailure::Busy; break;
            case net::AuthStatus::VersionMismatch: r.kind = ConnFailure::VersionMismatch; break;
            case net::AuthStatus::PairingCodeExpired: r.kind = ConnFailure::CodeExpired; break;
            case net::AuthStatus::DeviceNotPaired: r.kind = ConnFailure::DeviceNotPaired; break;
            default: r.kind = ConnFailure::VersionMismatch; break;
        }
        return r;
    }
    if (e.code == ErrorCode::Timeout) r.kind = ConnFailure::Timeout;
    else if (e.code == ErrorCode::Closed || e.code == ErrorCode::IoError) r.kind = ConnFailure::ConnectionLost;
    else if (e.code == ErrorCode::ProtocolError) r.kind = ConnFailure::VersionMismatch;
    else r.kind = ConnFailure::Other;
    return r;
}

bool IsTransient(const ConnError& e, bool afterStreaming) noexcept {
    switch (e.kind) {
        case ConnFailure::ConnectionLost: return true;
        // A session that was working and then times out / is refused is usually a short outage
        // (Wi-Fi roam, VPN reconnect, host restarting). Before it ever worked, these mean wrong
        // address, wrong network or blocked traffic: retrying only hides the reason.
        case ConnFailure::Timeout:
        case ConnFailure::Unreachable:
        case ConnFailure::Refused:
        case ConnFailure::Other: return afterStreaming;
        default: return false;
    }
}

std::wstring FailureTitle(ConnFailure k) {
    switch (k) {
        case ConnFailure::InvalidAddress: return L(L"Invalid address or invitation", L"Endereço ou convite inválido");
        case ConnFailure::InvalidCode: return L(L"Invalid pairing code", L"Código de pareamento inválido");
        case ConnFailure::HostUnknown: return L(L"This computer is not trusted yet", L"Este computador ainda não é confiável");
        case ConnFailure::Refused: return L(L"Connection refused by the destination", L"Conexão recusada pelo destino");
        case ConnFailure::Timeout: return L(L"The connection timed out", L"A conexão esgotou o tempo");
        case ConnFailure::Unreachable: return L(L"The destination is unreachable", L"O destino está inacessível");
        case ConnFailure::TlsFailed: return L(L"The secure connection (TLS) failed", L"A conexão segura (TLS) falhou");
        case ConnFailure::IdentityMismatch: return L(L"The host's TLS fingerprint does not match", L"A impressão digital TLS do host não confere");
        case ConnFailure::WrongCode: return L(L"The host rejected the pairing code", L"O host recusou o código de pareamento");
        case ConnFailure::CodeExpired: return L(L"The pairing code expired", L"O código de pareamento expirou");
        case ConnFailure::LockedOut: return L(L"Too many wrong codes: pairing is paused", L"Códigos errados demais: pareamento pausado");
        case ConnFailure::DeviceNotPaired: return L(L"This device is no longer paired", L"Este dispositivo não está mais pareado");
        case ConnFailure::ConsentRefused: return L(L"The host user declined the connection", L"O usuário do host recusou a conexão");
        case ConnFailure::Busy: return L(L"The host is busy with another client", L"O host está ocupado com outro cliente");
        case ConnFailure::VersionMismatch: return L(L"Different OrbitStream versions", L"Versões diferentes do OrbitStream");
        case ConnFailure::ConnectionLost: return L(L"The connection was lost", L"A conexão foi perdida");
        case ConnFailure::None: return {};
        default: return L(L"The connection failed", L"A conexão falhou");
    }
}

std::wstring FailureAdvice(ConnFailure k) {
    switch (k) {
        case ConnFailure::InvalidAddress:
            return L(L"Paste the complete invitation copied from the host (orbit://address:port/pair?fp=…).",
                     L"Cole o convite completo copiado do host (orbit://endereço:porta/pair?fp=…).");
        case ConnFailure::InvalidCode:
            return L(L"The code has 24 letters and digits, shown as XXXX-XXXX-XXXX-XXXX-XXXX-XXXX. Use Copy on the host.",
                     L"O código tem 24 letras e números, no formato XXXX-XXXX-XXXX-XXXX-XXXX-XXXX. Use Copiar no host.");
        case ConnFailure::HostUnknown:
            return L(L"Paste the invitation (orbit://…) copied from the host.", L"Cole o convite (orbit://…) copiado do host.");
        case ConnFailure::Refused:
            return L(L"The address answered but nothing is listening on that port: start hosting on the host and check the port in the invitation.",
                     L"O endereço respondeu, mas nada está escutando nessa porta: inicie a transmissão no host e confira a porta do convite.");
        case ConnFailure::Timeout:
            return L(L"No answer from the address. Check that both PCs are on the same network or VPN (e.g. both online in Radmin VPN), "
                     L"that the invitation uses the address of that network, and that the host is running. Traffic may also be blocked "
                     L"on the way (a firewall is one possibility, not confirmed).",
                     L"Sem resposta do endereço. Confira se os dois PCs estão na mesma rede ou VPN (ex.: ambos online no Radmin VPN), se o "
                     L"convite usa o endereço dessa rede e se o host está transmitindo. O tráfego também pode estar bloqueado no caminho "
                     L"(um firewall é uma possibilidade, não confirmada).");
        case ConnFailure::Unreachable:
            return L(L"This PC has no route to that address: connect the VPN or network that the address belongs to.",
                     L"Este PC não tem rota para esse endereço: conecte a VPN ou rede à qual o endereço pertence.");
        case ConnFailure::TlsFailed:
            return L(L"Something answered on that port but did not complete TLS. Check that the port belongs to OrbitStream Host.",
                     L"Algo respondeu nessa porta mas não completou o TLS. Confira se a porta é do OrbitStream Host.");
        case ConnFailure::IdentityMismatch:
            return L(L"Compare the fingerprint with the one shown on the host. Do not continue unless the host identity was reset on purpose.",
                     L"Compare a impressão digital com a exibida no host. Não continue a menos que a identidade do host tenha sido redefinida de propósito.");
        case ConnFailure::WrongCode:
            return L(L"Copy the current code again on the host (Show → Copy). Creating a new code invalidates the previous one.",
                     L"Copie novamente o código atual no host (Mostrar → Copiar). Gerar um novo código invalida o anterior.");
        case ConnFailure::CodeExpired:
            return L(L"Create a new code on the host and use it within its validity.", L"Gere um novo código no host e use-o dentro da validade.");
        case ConnFailure::LockedOut:
            return L(L"Wait a few minutes, then use the current code shown on the host.", L"Aguarde alguns minutos e use o código atual exibido no host.");
        case ConnFailure::DeviceNotPaired:
            return L(L"Pair again: paste the invitation and a new code.", L"Pareie de novo: cole o convite e um novo código.");
        case ConnFailure::ConsentRefused: return L(L"Ask the host user to allow the connection.", L"Peça ao usuário do host para permitir a conexão.");
        case ConnFailure::Busy: return L(L"Wait for the other client to disconnect.", L"Aguarde o outro cliente desconectar.");
        case ConnFailure::VersionMismatch: return L(L"Use the same OrbitStream version on both PCs.", L"Use a mesma versão do OrbitStream nos dois PCs.");
        case ConnFailure::ConnectionLost:
            return L(L"The network dropped during the session.", L"A rede caiu durante a sessão.");
        case ConnFailure::Other:
            return L(L"Open Technical details and copy them; Diagnostics also shows each step of the last attempt.",
                     L"Abra Detalhes técnicos e copie; o Diagnóstico também mostra cada etapa da última tentativa.");
        default: return {};
    }
}

std::wstring StageName(ConnStage s) {
    switch (s) {
        case ConnStage::Input: return L(L"Input check", L"Verificação dos dados");
        case ConnStage::Tcp: return L(L"TCP connection", L"Conexão TCP");
        case ConnStage::Tls: return L(L"TLS negotiation", L"Negociação TLS");
        case ConnStage::Identity: return L(L"Certificate verification", L"Verificação do certificado");
        case ConnStage::Authentication: return L(L"Pairing / authentication", L"Pareamento / autenticação");
        case ConnStage::Session: return L(L"Session", L"Sessão");
        default: return L"—";
    }
}

std::wstring TechnicalDetails(const ConnError& e, int attempts) {
    std::wstring tech;
    for (const char ch : e.technical) tech.push_back(static_cast<unsigned char>(ch) < 0x80 ? static_cast<wchar_t>(ch) : L'?');
    return std::format(L"{}: {} · {}: {} · {}: {} · {}", L(L"Stage", L"Etapa"), StageName(e.stage), L(L"code", L"código"),
                       e.systemCode && !net::IsAuthNative(e.systemCode) ? std::to_wstring(e.systemCode) : std::wstring(L"—"),
                       L(L"attempts", L"tentativas"), attempts, tech);
}

}  // namespace orbit::client
