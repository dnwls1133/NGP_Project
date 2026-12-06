#pragma once
#include "../../Shared/Protocol/ProtocolTypes.h"

#include <WinSock2.h>
#include <string>
#include <cstdint>

namespace network
{
#if defined(_DEBUG) && defined(_WINDOWS)
    struct TrafficStats
    {
        std::uint64_t tcpTxBytes = 0;
        std::uint64_t tcpRxBytes = 0;
        std::uint64_t udpTxBytes = 0;
        std::uint64_t udpRxBytes = 0;
        std::size_t maxUdpBytes = 0;
        std::size_t sendQueue = 0;
        std::size_t receiveQueue = 0;
    };
#endif

    enum class NetworkRole
    {
        Host,
        Client
    };

    enum class NetworkState
    {
        Stopped,        // 중지
        Starting,       // 시작 준비 중
        Listening,      // 연결 대기
        Connecting,     // 연결 중
        Connected       // 연결 됨
    };

    enum class TransportType
    {
        TCP = IPPROTO_TCP,
        UDP = IPPROTO_UDP
    };

    struct NetworkConfig
    {
        NetworkRole role = NetworkRole::Client;

        std::string hostIp = "127.0.0.1";
        std::uint16_t tcpPort = 40000;
        std::uint16_t udpPort = 40001;

        int connectTimeoutMs = 5000;
    };

    struct ReceivedMessage
    {
        TransportType transport = TransportType::TCP;
        sockaddr_in sender{};
        protocol::Message message{};
        std::uint64_t receivedTimeMs = 0;
    };

    enum class NetworkEventType
    {
        Listening,
        Connected,
        Disconnected,
        Error
    };

    struct NetworkEvent
    {
        NetworkEventType type = NetworkEventType::Error;
        sockaddr_in peer{};
        int socketError = 0;
        protocol::CodecError codecError = protocol::CodecError::NONE;
    };

    enum class NetworkResult
    {
        Success,
        NotInitialized,
        AlreadyRunning,
        NotConnected,
        InvalidArgument,
        WrongTransport,
        StartupFailed,
        QueueFull,
        AddressUnavailable,
        UdpPeerNotSet
    };
}
