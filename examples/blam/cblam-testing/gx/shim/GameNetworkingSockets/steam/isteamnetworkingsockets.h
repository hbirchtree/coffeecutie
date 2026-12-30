#pragma once

/* As much of GameNetworkingSockets as networking.cpp asks of it, over the
 * plain UDP that BlamGCGateway takes (gx/gateway_link.cpp). A client only:
 * whatever hosts a game fails. */

#include <peripherals/libc/types.h>

#include <cstring>

using libc_types::i64;
using libc_types::u16;
using libc_types::u32;

using HSteamNetConnection   = u32;
using HSteamListenSocket    = u32;
using HSteamNetPollGroup    = u32;
using SteamNetworkingErrMsg = char[128];

constexpr HSteamNetConnection k_HSteamNetConnection_Invalid = 0;
constexpr HSteamListenSocket  k_HSteamListenSocket_Invalid  = 0;
constexpr HSteamNetPollGroup  k_HSteamNetPollGroup_Invalid  = 0;

enum EResult
{
    k_EResultOK   = 1,
    k_EResultFail = 2,
};

enum ESteamNetworkingConnectionState
{
    k_ESteamNetworkingConnectionState_None                   = 0,
    k_ESteamNetworkingConnectionState_Connecting             = 1,
    k_ESteamNetworkingConnectionState_FindingRoute           = 2,
    k_ESteamNetworkingConnectionState_Connected              = 3,
    k_ESteamNetworkingConnectionState_ClosedByPeer           = 4,
    k_ESteamNetworkingConnectionState_ProblemDetectedLocally = 5,
    k_ESteamNetworkingConnectionState_Dead                   = -3,
};

enum ESteamNetConnectionEnd
{
    k_ESteamNetConnectionEnd_App_Min               = 1000,
    k_ESteamNetConnectionEnd_App_Generic           = k_ESteamNetConnectionEnd_App_Min,
    k_ESteamNetConnectionEnd_App_Max               = 1999,
    k_ESteamNetConnectionEnd_Local_OfflineMode     = 3001,
    k_ESteamNetConnectionEnd_Local_NetworkConfig   = 3004,
    k_ESteamNetConnectionEnd_Remote_BadCrypt       = 4002,
    k_ESteamNetConnectionEnd_Remote_BadCert        = 4003,
    k_ESteamNetConnectionEnd_Misc_Timeout          = 5003,
    k_ESteamNetConnectionEnd_Misc_P2P_Rendezvous   = 5008,
    k_ESteamNetConnectionEnd_Misc_P2P_NAT_Firewall = 5009,
};

enum ESteamNetworkingConfigValue
{
    k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
    k_ESteamNetworkingConfig_FakePacketJitter_Recv_Avg,
    k_ESteamNetworkingConfig_FakePacketJitter_Recv_Max,
    k_ESteamNetworkingConfig_FakePacketJitter_Recv_Pct,
    k_ESteamNetworkingConfig_FakePacketJitter_Send_Avg,
    k_ESteamNetworkingConfig_FakePacketJitter_Send_Max,
    k_ESteamNetworkingConfig_FakePacketJitter_Send_Pct,
    k_ESteamNetworkingConfig_FakePacketLag_Recv,
    k_ESteamNetworkingConfig_FakePacketLag_Send,
    k_ESteamNetworkingConfig_FakePacketLoss_Recv,
    k_ESteamNetworkingConfig_FakePacketLoss_Send,
    k_ESteamNetworkingConfig_LogLevel_P2PRendezvous,
    k_ESteamNetworkingConfig_P2P_STUN_ServerList,
    k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable,
    k_ESteamNetworkingConfig_PinnedRootCertPublicKey,
    k_ESteamNetworkingConfig_SymmetricConnect,
    k_ESteamNetworkingConfig_TimeoutInitial,
};

enum ESteamNetworkingSocketsDebugOutputType
{
    k_ESteamNetworkingSocketsDebugOutputType_Msg,
    k_ESteamNetworkingSocketsDebugOutputType_Verbose,
    k_ESteamNetworkingSocketsDebugOutputType_Everything,
};

constexpr int k_nSteamNetworkingSend_UnreliableNoNagle = 1;
constexpr int k_nSteamNetworkingSend_Reliable          = 8;

constexpr int k_nSteamNetworkConnectionInfoFlags_Unauthenticated = 1;
constexpr int k_nSteamNetworkConnectionInfoFlags_Fast            = 8;
constexpr int k_nSteamNetworkConnectionInfoFlags_Relayed         = 16;

constexpr int k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_Disable = 0;
constexpr int k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_All     = 0x7fffffff;

struct SteamNetworkingIPAddr
{
    u32 ip{0};
    u16 port{0};

    void Clear()
    {
        *this = {};
    }
    void SetIPv4(u32 addr, u16 at)
    {
        ip   = addr;
        port = at;
    }
    bool IsIPv4() const
    {
        return true;
    }
    bool IsIPv6AllZeros() const
    {
        return false;
    }
    u32 GetIPv4() const
    {
        return ip;
    }
    bool ParseString(char const* text);
    void ToString(char* out, size_t size, bool with_port) const;
};

struct SteamNetworkingIdentity
{
    void Clear()
    {
    }
    void SetLocalHost()
    {
    }
    void SetGenericString(char const*)
    {
    }
    bool IsInvalid() const
    {
        return true;
    }
    bool IsLocalHost() const
    {
        return true;
    }
    char const* GetGenericString() const
    {
        return "";
    }
};

struct SteamNetConnectionInfo_t
{
    SteamNetworkingIdentity         m_identityRemote;
    HSteamListenSocket              m_hListenSocket{0};
    SteamNetworkingIPAddr           m_addrRemote;
    ESteamNetworkingConnectionState m_eState{k_ESteamNetworkingConnectionState_None};
    int                             m_eEndReason{0};
    char                            m_szEndDebug[64]{};
    char                            m_szConnectionDescription[16]{};
    int                             m_nFlags{k_nSteamNetworkConnectionInfoFlags_Unauthenticated};
};

struct SteamNetConnectionStatusChangedCallback_t
{
    HSteamNetConnection             m_hConn{0};
    SteamNetConnectionInfo_t        m_info;
    ESteamNetworkingConnectionState m_eOldState{k_ESteamNetworkingConnectionState_None};
};

struct SteamNetConnectionRealTimeStatus_t
{
    int   m_nPing{0};
    float m_flOutPacketsPerSec{0.f}, m_flOutBytesPerSec{0.f}, m_flInBytesPerSec{0.f};
    int   m_nSendRateBytesPerSecond{0}, m_cbPendingUnreliable{0}, m_cbPendingReliable{0}, m_cbSentUnackedReliable{0};
    i64   m_usecQueueTime{0};
};

struct SteamNetworkingConfigValue_t
{
    ESteamNetworkingConfigValue key{};
    void*                       ptr{nullptr};

    void SetPtr(ESteamNetworkingConfigValue k, void* value)
    {
        key = k;
        ptr = value;
    }
    void SetString(ESteamNetworkingConfigValue k, char const*)
    {
        key = k;
    }
    void SetInt32(ESteamNetworkingConfigValue k, int)
    {
        key = k;
    }
};

struct SteamNetworkingMessage_t
{
    void*               m_pData{nullptr};
    int                 m_cbSize{0};
    HSteamNetConnection m_conn{0};
    i64                 m_usecTimeReceived{0};
    int                 m_nFlags{0};
    u16                 m_idxLane{0};
    void (*m_pfnFreeData)(SteamNetworkingMessage_t*){nullptr};

    void const* GetData() const
    {
        return m_pData;
    }
    u32 GetSize() const
    {
        return m_cbSize;
    }
    void Release()
    {
        if(m_pfnFreeData)
            m_pfnFreeData(this);
        delete this;
    }
};

struct ISteamNetworkingSockets
{
    HSteamNetConnection ConnectByIPAddress(
        SteamNetworkingIPAddr const& server, int count, SteamNetworkingConfigValue_t const* options);
    bool CloseConnection(HSteamNetConnection connection, int reason, char const* debug, bool linger);
    void SendMessages(int count, SteamNetworkingMessage_t* const* messages, i64* results, bool free_failed);
    int  ReceiveMessagesOnConnection(HSteamNetConnection connection, SteamNetworkingMessage_t** out, int max);
    bool GetConnectionInfo(HSteamNetConnection connection, SteamNetConnectionInfo_t* out);
    int  GetConnectionRealTimeStatus(
         HSteamNetConnection connection, SteamNetConnectionRealTimeStatus_t* out, int lanes, void* lane_status);
    void RunCallbacks();

    int ConfigureConnectionLanes(HSteamNetConnection, int, int const*, u16 const*)
    {
        return k_EResultOK;
    }
    void ResetIdentity(SteamNetworkingIdentity const*)
    {
    }

    /* A server's */
    int AcceptConnection(HSteamNetConnection)
    {
        return k_EResultFail;
    }
    HSteamListenSocket CreateListenSocketIP(SteamNetworkingIPAddr const&, int, SteamNetworkingConfigValue_t const*)
    {
        return k_HSteamListenSocket_Invalid;
    }
    HSteamListenSocket CreateListenSocketP2P(int, int, SteamNetworkingConfigValue_t const*)
    {
        return k_HSteamListenSocket_Invalid;
    }
    bool CloseListenSocket(HSteamListenSocket)
    {
        return false;
    }
    bool GetListenSocketAddress(HSteamListenSocket, SteamNetworkingIPAddr*)
    {
        return false;
    }
    HSteamNetPollGroup CreatePollGroup()
    {
        return k_HSteamNetPollGroup_Invalid;
    }
    bool DestroyPollGroup(HSteamNetPollGroup)
    {
        return false;
    }
    bool SetConnectionPollGroup(HSteamNetConnection, HSteamNetPollGroup)
    {
        return false;
    }
    int ReceiveMessagesOnPollGroup(HSteamNetPollGroup, SteamNetworkingMessage_t**, int)
    {
        return 0;
    }
};

struct ISteamNetworkingUtils
{
    SteamNetworkingMessage_t* AllocateMessage(int)
    {
        return new SteamNetworkingMessage_t;
    }
    i64  GetLocalTimestamp();
    void SetDebugOutputFunction(
        ESteamNetworkingSocketsDebugOutputType, void (*)(ESteamNetworkingSocketsDebugOutputType, char const*))
    {
    }
    template<typename T>
    bool SetGlobalConfigValueInt32(ESteamNetworkingConfigValue, T)
    {
        return true;
    }
    template<typename T>
    bool SetGlobalConfigValueFloat(ESteamNetworkingConfigValue, T)
    {
        return true;
    }
    bool SetGlobalConfigValueString(ESteamNetworkingConfigValue, char const*)
    {
        return true;
    }
};

ISteamNetworkingSockets* SteamNetworkingSockets();
ISteamNetworkingUtils*   SteamNetworkingUtils();

inline bool GameNetworkingSockets_Init(SteamNetworkingIdentity const*, SteamNetworkingErrMsg&)
{
    return true;
}

/* A server's certificate */
inline bool SteamNetworkingSockets_GetSelfSignedCertBlobToSign(
    ISteamNetworkingSockets*, int, int*, void*, SteamNetworkingErrMsg&)
{
    return false;
}
inline bool SteamNetworkingSockets_InstallSelfSignedCert(
    ISteamNetworkingSockets*, void const*, int, void const*, int, void const*, int, SteamNetworkingErrMsg&)
{
    return false;
}
