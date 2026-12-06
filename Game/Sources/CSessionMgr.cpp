#include "Pch.h"
#include "CSessionMgr.h"
#include "CNetworkMgr.h"

#include <bcrypt.h>
#include <iostream>
#include <Ws2tcpip.h>
#include <charconv>
#include <string_view>
#include <new>
#include <utility>
#include <chrono>

#pragma comment(lib, "Bcrypt.lib")

// #define LOG_EVENT

namespace network
{
    static std::uint64_t NowMs()
    {
        using namespace std::chrono;
        return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
    }

    static protocol::EventId GetGameEventId(const protocol::Message& message) noexcept
    {
        if (const auto* spawn = std::get_if<protocol::SpawnPayload>(&message.payload))
            return spawn->eventId;

        if (const auto* despawn = std::get_if<protocol::DespawnPayload>(&message.payload))
            return despawn->eventId;

        if (const auto* combat = std::get_if<protocol::CombatEventPayload>(&message.payload))
            return combat->eventId;

        if (const auto* result = std::get_if<protocol::ResultPayload>(&message.payload))
            return result->eventId;

        return 0;
    }

    static std::string GetCombatEventKindText(const protocol::CombatEventKind& kind) noexcept
    {
        switch (kind)
        {
        case protocol::CombatEventKind::DAMAGE_APPLIED: return "DAMAGE_APPLIED";
        case protocol::CombatEventKind::ENTITY_DIED: return "ENTITY_DIED";
        case protocol::CombatEventKind::ITEM_PICKED: return "ITEM_PICKED";
        case protocol::CombatEventKind::SCORE_CHANGED: return "SCORE_CHANGED";
        default: return "";
        }
    }

#ifdef _DEBUG
    static void LogGameEvent(const char* label, const protocol::Message& message)
    {
        const auto eventId = GetGameEventId(message);
        if (eventId == 0)
            return;

        const auto& header = message.header;
        const char* typeText = nullptr;

        switch (header.type)
        {
        case protocol::MessageType::SPAWN:   typeText = "SPAWN"; break;
        case protocol::MessageType::DESPAWN: typeText = "DESPAWN"; break;
        case protocol::MessageType::COMBAT_EVENT: typeText = "COMBAT_EVENT"; break;
        case protocol::MessageType::RESULT:       typeText = "RESULT"; break;
        default:                                 return;
        }

        std::cout << label << " type=" << typeText;

        switch (header.type)
        {
        case protocol::MessageType::SPAWN:
        {
            if (const auto* spawn = std::get_if<protocol::SpawnPayload>(&message.payload))
            {
                std::cout << " kind=" << static_cast<unsigned int>(spawn->kind)
                    << " subType=" << static_cast<unsigned int>(spawn->subType)
                    << " objectId=" << spawn->objectId;
            }
            break;
        }

        case protocol::MessageType::DESPAWN:
        {
            if (const auto* despawn = std::get_if<protocol::DespawnPayload>(&message.payload))
            {
                std::cout << " objectId=" << despawn->objectId;
            }
            break;
        }

        case protocol::MessageType::COMBAT_EVENT: {
            const auto* combat = std::get_if<protocol::CombatEventPayload>(&message.payload);
            if (!combat)
                break;

            std::cout << " kind=" << GetCombatEventKindText(combat->kind);
        } break;

        case protocol::MessageType::RESULT: {
            const auto* result = std::get_if<protocol::ResultPayload>(&message.payload);
            if (!result)
                break;

            switch (result->outcome)
            {
            case protocol::MatchOutcome::DEFEAT:
                std::cout << " MatchOutcome=DEFEAT";
                break;
            case protocol::MatchOutcome::VICTORY:
                std::cout << " MatchOutcome=VICTORY";
                break;
            default:
                std::cout << " MatchOutcome=INVALID";
                break;
            }
                
        } break;
        default:
            break;
        }

        std::cout << " sessionId=" << header.sessionId
            << " hostTick=" << header.hostTick
            << " eventId=" << eventId
            << " sequence=" << header.sequence << '\n';
    }
#endif

    CSessionMgr::CSessionMgr(CNetworkMgr& network) : network(network) {}

    NetworkResult CSessionMgr::StartHost(unsigned short tcpPort, unsigned short udpPort)
    {
        std::string selectedIp;
        if (!network.FindLocalIpv4(selectedIp))
        {
            std::cerr << "[HOST] No usable local IPv4 address\n";
            return NetworkResult::AddressUnavailable;
        }

#if _DEBUG
        std::cout << selectedIp << std::endl;
#endif

        const auto result = network.StartHost(tcpPort, udpPort);
        if (result == NetworkResult::Success)
        {
            BeginSession(NetworkRole::Host);
            hostIp = std::move(selectedIp);
            this->tcpPort = tcpPort;
            hostUdpPort = udpPort;
        }

        return result;
    }

    NetworkResult CSessionMgr::StartClient(const std::string& hostIp, unsigned short tcpPort, unsigned short udpPort)
    {
        std::cout << "[CLIENT] Join Request. IP=" << hostIp << ", TCP=40000, UDP=40001\n";

        const auto result = network.StartClient(hostIp, tcpPort, udpPort);

        if (result == NetworkResult::Success)
        {
            BeginSession(NetworkRole::Client);
            this->hostIp = hostIp;
            this->tcpPort = tcpPort;
            hostUdpPort = udpPort;
        }

        return result;
    }

    bool CSessionMgr::SetRole(network::NetworkRole newRole)
    {
        if (state != SessionState::Idle)
            return false;

        if (newRole != NetworkRole::Host && newRole != NetworkRole::Client)
            return false;

        role = newRole;
        return true;
    }

    net::SendResult CSessionMgr::RequestReady(bool ready)
    {
        if (role != NetworkRole::Client || state != SessionState::UdpRegistered)
            return net::SendResult::InvalidRequest;

        protocol::ReadyPayload payload{};
        payload.playerId = clientSlot;
        payload.isReady = ready ? 1 : 0;

        protocol::Message request{};
        request.header.type = protocol::MessageType::READY;
        request.header.sessionId = sessionId;
        request.payload = payload;

        return network.EnqueueSend(net::Channel::Tcp, request);
    }

    net::SendResult CSessionMgr::RequestLoad()
    {
        if (role != NetworkRole::Host || state != SessionState::UdpRegistered || !clientReady)
            return net::SendResult::InvalidRequest;

        protocol::Message message{};
        message.header.type = protocol::MessageType::LOAD;
        message.header.sessionId = sessionId;
        message.payload = protocol::LoadPayload{};

        const auto result = network.EnqueueSend(net::Channel::Tcp, message);
        if (result == net::SendResult::Queued)
            state = SessionState::Loading;

        return result;
    }

    bool CSessionMgr::NotifyLocalLoaded()
    {
        if (state != SessionState::Loading)
            return false;

        if (localLoaded)
            return true;

        if (role == NetworkRole::Client)
        {
            protocol::LoadedPayload payload{};
            payload.playerId = clientSlot;

            protocol::Message message{};
            message.header.type = protocol::MessageType::LOADED;
            message.header.sessionId = sessionId;
            message.payload = payload;

            if (network.EnqueueSend(net::Channel::Tcp, message) != net::SendResult::Queued)
                return false;
        }

        localLoaded = true;
        return true;
    }

    net::SendResult CSessionMgr::RequestStart(std::uint32_t startHostTick)
    {
        if (role != NetworkRole::Host || state != SessionState::Loading ||
            !localLoaded || !clientLoaded)
        {
            return net::SendResult::InvalidRequest;
        }

        protocol::StartPayload payload{};
        payload.startHostTick = startHostTick;


        protocol::Message message{};
        message.header.type = protocol::MessageType::START;
        message.header.sessionId = sessionId;
        message.header.hostTick = startHostTick;
        message.payload = payload;

        const auto result = network.EnqueueSend(net::Channel::Tcp, message);
        if (result == net::SendResult::Queued)
        {
            startInfo = payload;
            EnterStarted();
        }

        return result;
    }

    bool CSessionMgr::EncodeRoomCode(const std::string& ip, std::string& outCode)
    {
        in_addr address{};

        // 문자열 중간의 널 문자로 뒷부분이 무시되는 입력도 거부
        if (ip.find('\0') != std::string::npos || inet_pton(AF_INET, ip.c_str(), &address) != 1)
        {
            outCode.clear();
            return false;
        }

        const std::uint32_t value = ntohl(address.s_addr);
        constexpr std::string_view HEX = "0123456789ABCDEF";

        std::string result;
        result.reserve(ROOM_CODE_LENGTH);

        for (int shift = 28; shift >= 0; shift -= 4)
        {
            result.push_back(HEX[(value >> shift) & 0xFu]);
        }

        outCode = std::move(result);
        return true;
    }

    bool CSessionMgr::DecodeRoomCode(const std::string& code, std::string& outIp)
    {
        if (code.size() != ROOM_CODE_LENGTH)
        {
            outIp.clear();
            return false;
        }

        // from_chars가 허용할 수 있는 부호 등의 입력도 명시적으로 거부
        if (code.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        {
            outIp.clear();
            return false;
        }

        std::uint32_t value = 0;
        const char* begin = code.data();
        const char* end = begin + code.size();
        const auto parsed = std::from_chars(begin, end, value, 16);

        if (parsed.ec != std::errc{} || parsed.ptr != end)
        {
            outIp.clear();
            return false;
        }

        std::string result = std::to_string((value >> 24) & 0xFFu);
        result += "." + std::to_string((value >> 16) & 0xFFu);
        result += "." + std::to_string((value >> 8) & 0xFFu);
        result += "." + std::to_string(value & 0xFFu);
        outIp = std::move(result);
        return true;
    }

    std::string CSessionMgr::GetRoomCode() const
    {
        if (!IsHost() || state == SessionState::Idle)
            return {};

        std::string code;
        EncodeRoomCode(hostIp, code);
        return code;
    }

    NetworkResult CSessionMgr::JoinRoom(const std::string& code, unsigned short tcpPort, unsigned short udpPort)
    {
        if (state != SessionState::Idle)
            return NetworkResult::AlreadyRunning;

        std::string decodedIp;
        if (!DecodeRoomCode(code, decodedIp))
            return NetworkResult::InvalidArgument;

        return StartClient(decodedIp, tcpPort, udpPort);
    }

    void CSessionMgr::BeginSession(NetworkRole newRole)
    {
        role = newRole;
        lastNetworkEvent = {};
        state = SessionState::Starting;
        ResetHandshake();
    }

    bool CSessionMgr::CanProcessReceivedMessage() const
    {
        switch (state)
        {
        case SessionState::AwaitingJoin:
        case SessionState::AwaitingAccept:
        case SessionState::AwaitingUdpRegister:
        case SessionState::AwaitingUdpAck:
        case SessionState::UdpRegistered:
        case SessionState::Loading:
        case SessionState::Started:
            return true;

        default:
            return false;
        }
    }

    void CSessionMgr::HandleReceivedMessage(ReceivedMessage received)
    {
        switch (state)
        {
        case SessionState::AwaitingJoin:
            HandleJoin(received);
            break;

        case SessionState::AwaitingAccept:
            HandleJoinReply(received);
            break;

        case SessionState::AwaitingUdpRegister:
            HandleUdpRegister(received);
            break;

        case SessionState::AwaitingUdpAck:
            HandleUdpAck(received);
            break;

        case SessionState::UdpRegistered:
            if (IsHost())
                HandleReady(received);
            else if (received.message.header.type == protocol::MessageType::LOAD)
                HandleLoad(received);
            else
                HandleRoomState(received);
            break;

        case SessionState::Loading:
            // TCP START보다 먼저 도착한 UDP 상태를 보관한다.
            if (!IsHost() && localLoaded && received.message.header.type == protocol::MessageType::STATE_SNAPSHOT)
            {
                HandleGameMessage(std::move(received));
            }
            else
            {
                HandleLoadingMessage(received);
            }
            break;

        case SessionState::Started:
            HandleGameMessage(std::move(received));
            break;

        default:
            break;
        }
    }

    void CSessionMgr::EnterStarted()
    {
        const auto nowMs = NowMs();
        lastValidReceiveMs = nowMs;
        lastHeartbeatQueuedMs = nowMs;
        state = SessionState::Started;
#if defined(_DEBUG) && defined(_WINDOWS)
        StartTrafficLog(nowMs);
#endif
    }

    void CSessionMgr::UpdateHeartbeat()
    {
        constexpr std::uint64_t HEARTBEAT_INTERVAL_MS = 1000;
        constexpr std::uint64_t RECEIVE_TIMEOUT_MS = 5000;

        const auto nowMs = NowMs();

        if (nowMs - lastValidReceiveMs >= RECEIVE_TIMEOUT_MS)
        {
            lastNetworkEvent = NetworkEvent{ NetworkEventType::Disconnected, peerTcpAddress, WSAETIMEDOUT };
#if defined(_DEBUG) && defined(_WINDOWS)
            WriteTrafficSample("heartbeat_timeout", &lastNetworkEvent);
#endif

            network.Shutdown();
            ResetHandshake();
            state = SessionState::Disconnected;
            return;
        }

        if (nowMs - lastHeartbeatQueuedMs < HEARTBEAT_INTERVAL_MS)
            return;

        protocol::Message heartbeat{};
        heartbeat.header.type = protocol::MessageType::HEARTBEAT;
        heartbeat.header.sessionId = sessionId;
        heartbeat.payload = protocol::HeartbeatPayload{};

        if (network.EnqueueSend(net::Channel::Tcp, heartbeat) == net::SendResult::Queued)
            lastHeartbeatQueuedMs = nowMs;
    }

    void CSessionMgr::Update()
    {
        NetworkEvent event{};
        while (state != SessionState::Idle && state != SessionState::Failed && state != SessionState::Disconnected && network.TryPopEvent(event))
        {
            HandleNetworkEvent(event);
        }

        constexpr std::size_t MAX_MESSAGES_PER_UPDATE = 64;

        for (std::size_t i = 0; i < MAX_MESSAGES_PER_UPDATE; ++i)
        {
            if (!CanProcessReceivedMessage())
                break;

            ReceivedMessage received{};
            if (!network.TryReceive(received))
                break;

            HandleReceivedMessage(std::move(received));
        }

        if (state == SessionState::Started)
        {
#if defined(_DEBUG) && defined(_WINDOWS)
            WriteTrafficSample();
#endif
            UpdateHeartbeat();
        }
    }

    void CSessionMgr::HandleNetworkEvent(const NetworkEvent& event)
    {
        lastNetworkEvent = event;

        switch (event.type)
        {
        case NetworkEventType::Listening:
            if (role == NetworkRole::Host && state == SessionState::Starting)
                state = SessionState::Listening;
            break;

        case NetworkEventType::Connected:
        {
            if (state != SessionState::Starting && state != SessionState::Listening)
                break;

            peerTcpAddress = event.peer;

            if (role == NetworkRole::Host)
            {
                state = SessionState::AwaitingJoin;
                break;
            }

            // 기본 헤더와 본문은 세션 발급 전의 JOIN
            const protocol::Message join{};
            const auto result = network.EnqueueSend(net::Channel::Tcp, join);
            state = result == net::SendResult::Queued ? SessionState::AwaitingAccept : SessionState::Failed;
            break;
        }

        case NetworkEventType::Disconnected:
#if defined(_DEBUG) && defined(_WINDOWS)
            WriteTrafficSample("peer_disconnected", &event);
#endif
            state = SessionState::Disconnected;
            break;

        case NetworkEventType::Error:
#if defined(_DEBUG) && defined(_WINDOWS)
            WriteTrafficSample("network_error", &event);
#endif
            state = SessionState::Failed;
            break;
        }
    }

    void CSessionMgr::HandleJoin(const ReceivedMessage& received)
    {
        const auto& message = received.message;

        if (received.transport != TransportType::TCP ||
            message.header.type != protocol::MessageType::JOIN ||
            message.header.sessionId != 0 ||
            !std::holds_alternative<protocol::JoinPayload>(message.payload))
        {
            SendReject(protocol::RejectReason::INTERNAL_ERROR);
            return;
        }

        std::uint32_t newSessionId = 0;
        protocol::UdpToken newToken = 0;

        if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&newSessionId), static_cast<ULONG>(sizeof(newSessionId)), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0 ||
            BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&newToken), static_cast<ULONG>(sizeof(newToken)), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0 ||
            newSessionId == 0 || newToken == 0)
        {
            SendReject(protocol::RejectReason::INTERNAL_ERROR);
            return;
        }

        protocol::AcceptPayload payload{};
        payload.assignedPlayerId = 1;
        payload.udpToken = newToken;

        protocol::Message reply{};
        reply.header.type = protocol::MessageType::ACCEPT;
        reply.header.sessionId = newSessionId;
        reply.payload = payload;

        if (network.EnqueueSend(net::Channel::Tcp, reply) != net::SendResult::Queued)
        {
            state = SessionState::Failed;
            return;
        }

        sessionId = newSessionId;
        udpToken = newToken;
        clientSlot = payload.assignedPlayerId;
        state = SessionState::AwaitingUdpRegister;
    }

    void CSessionMgr::HandleJoinReply(const ReceivedMessage& received)
    {
        const auto& message = received.message;

        if (received.transport != TransportType::TCP)
        {
            state = SessionState::Failed;
            return;
        }

        if (message.header.type == protocol::MessageType::REJECT)
        {
            const auto* payload = std::get_if<protocol::RejectPayload>(&message.payload);
            if (payload)
            {
                rejectReason = payload->reason;
                state = SessionState::Rejected;
                return;
            }
        }

        if (message.header.type == protocol::MessageType::ACCEPT)
        {
            const auto* payload = std::get_if<protocol::AcceptPayload>(&message.payload);
            if (payload && message.header.sessionId != 0 && payload->assignedPlayerId == 1 && payload->udpToken != 0)
            {
                sessionId = message.header.sessionId;
                udpToken = payload->udpToken;
                clientSlot = payload->assignedPlayerId;
                SendUdpRegister();
                return;
            }
        }

        state = SessionState::Failed;
    }

    void CSessionMgr::SendReject(protocol::RejectReason reason)
    {
        protocol::RejectPayload payload{};
        payload.reason = reason;

        protocol::Message reply{};
        reply.header.type = protocol::MessageType::REJECT;
        reply.payload = payload;

        if (network.EnqueueSend(net::Channel::Tcp, reply) != net::SendResult::Queued)
        {
            state = SessionState::Failed;
            return;
        }

        rejectReason = reason;
        state = SessionState::Rejected;
    }

    void CSessionMgr::ResetHandshake()
    {
        sessionId = 0;
        udpToken = 0;
        clientSlot = protocol::INVALID_PLAYER_SLOT;
        rejectReason = protocol::RejectReason::NONE;
        localLoaded = false;
        clientLoaded = false;
        clientReady = false;
        startInfo = {};
        peerTcpAddress = {};
        peerUdpAddress = {};
        gameReceiveQueue.clear();
        acceptedEventIds.clear();
        playerInputSequence = 0;
        lastValidReceiveMs = 0;
        lastHeartbeatQueuedMs = 0;
    }

    void CSessionMgr::SendUdpRegister()
    {
        protocol::UdpRegisterPayload payload{};
        payload.playerId = clientSlot;
        payload.udpToken = udpToken;

        protocol::Message request{};
        request.header.type = protocol::MessageType::UDP_REGISTER;
        request.header.sessionId = sessionId;
        request.payload = payload;

        if (network.EnqueueSend(net::Channel::Udp, request) != net::SendResult::Queued)
        {
            state = SessionState::Failed;
            return;
        }

        state = SessionState::AwaitingUdpAck;
    }

    void CSessionMgr::HandleUdpRegister(const ReceivedMessage& received)
    {
        const auto& message = received.message;
        if (received.transport != TransportType::UDP ||
            message.header.type != protocol::MessageType::UDP_REGISTER ||
            message.header.sessionId != sessionId)
        {
            return;
        }

        const auto* payload = std::get_if<protocol::UdpRegisterPayload>(&message.payload);
        if (!payload || payload->playerId != clientSlot || payload->udpToken != udpToken)
            return;

        if (received.sender.sin_family != AF_INET ||
            received.sender.sin_port == 0 ||
            received.sender.sin_addr.s_addr != peerTcpAddress.sin_addr.s_addr)
        {
            return;
        }

        if (network.SetUdpPeer(received.sender) != NetworkResult::Success)
        {
            state = SessionState::Failed;
            return;
        }

        protocol::UdpAckPayload ackPayload{};
        ackPayload.playerId = clientSlot;
        ackPayload.registered = 1;

        protocol::Message reply{};
        reply.header.type = protocol::MessageType::UDP_ACK;
        reply.header.sessionId = sessionId;
        reply.payload = ackPayload;

        if (network.EnqueueSend(net::Channel::Udp, reply) != net::SendResult::Queued)
        {
            state = SessionState::Failed;
            return;
        }
        peerUdpAddress = received.sender;
        state = SessionState::UdpRegistered;
    }

    void CSessionMgr::HandleUdpAck(const ReceivedMessage& received)
    {
        const auto& message = received.message;
        if (received.transport != TransportType::UDP ||
            message.header.type != protocol::MessageType::UDP_ACK ||
            message.header.sessionId != sessionId)
        {
            return;
        }

        if (received.sender.sin_family != AF_INET ||
            received.sender.sin_addr.s_addr != peerTcpAddress.sin_addr.s_addr ||
            received.sender.sin_port != htons(hostUdpPort))
        {
            return;
        }

        const auto* payload = std::get_if<protocol::UdpAckPayload>(&message.payload);

        if (!payload || payload->playerId != clientSlot || payload->registered != 1)
            return;

        peerUdpAddress = received.sender;
        state = SessionState::UdpRegistered;
    }

    void CSessionMgr::HandleReady(const ReceivedMessage& received)
    {
        const auto& message = received.message;
        if (received.transport != TransportType::TCP ||
            message.header.type != protocol::MessageType::READY ||
            message.header.sessionId != sessionId)
        {
            return;
        }

        const auto* ready = std::get_if<protocol::ReadyPayload>(&message.payload);
        if (!ready || ready->playerId != clientSlot || ready->isReady > 1)
            return;

        protocol::RoomStatePayload room{};
        room.slots[0] = protocol::RoomSlotState{ 0, 1, 1, 1 };
        room.slots[clientSlot] = protocol::RoomSlotState{ clientSlot, 1, ready->isReady, 1 };

        protocol::Message reply{};
        reply.header.type = protocol::MessageType::ROOM_STATE;
        reply.header.sessionId = sessionId;
        reply.payload = room;

        if (network.EnqueueSend(net::Channel::Tcp, reply) != net::SendResult::Queued)
        {
            state = SessionState::Failed;
            return;
        }

        clientReady = ready->isReady == 1;
    }

    void CSessionMgr::HandleRoomState(const ReceivedMessage& received)
    {
        const auto& message = received.message;
        if (received.transport != TransportType::TCP ||
            message.header.type != protocol::MessageType::ROOM_STATE ||
            message.header.sessionId != sessionId)
        {
            return;
        }

        const auto* room = std::get_if<protocol::RoomStatePayload>(&message.payload);
        if (!room || clientSlot >= room->slots.size())
            return;

        const auto& slot = room->slots[clientSlot];
        if (slot.playerId != clientSlot || slot.connected != 1 || slot.udpRegistered != 1)
            return;

        clientReady = slot.ready == 1;
    }

    void CSessionMgr::HandleLoad(const ReceivedMessage& received)
    {
        const auto& message = received.message;
        if (received.transport != TransportType::TCP ||
            message.header.type != protocol::MessageType::LOAD ||
            message.header.sessionId != sessionId ||
            !clientReady)
        {
            return;
        }

        const auto* payload = std::get_if<protocol::LoadPayload>(&message.payload);
        if (payload && payload->stageId == 1)
            state = SessionState::Loading;
    }

    void CSessionMgr::HandleLoadingMessage(const ReceivedMessage& received)
    {
        const auto& message = received.message;
        if (received.transport != TransportType::TCP || message.header.sessionId != sessionId)
            return;

        if (role == NetworkRole::Host)
        {
            if (message.header.type != protocol::MessageType::LOADED)
                return;

            const auto* payload = std::get_if<protocol::LoadedPayload>(&message.payload);
            if (payload && payload->playerId == clientSlot)
                clientLoaded = true;

            return;
        }

        if (message.header.type != protocol::MessageType::START || !localLoaded)
            return;

        const auto* payload = std::get_if<protocol::StartPayload>(&message.payload);
        if (!payload || message.header.hostTick != payload->startHostTick)
        {
            state = SessionState::Failed;
            return;
        }

        startInfo = *payload;
        EnterStarted();
    }

    void CSessionMgr::Stop()
    {
        if (state == SessionState::Idle)
            return;

#if defined(_DEBUG) && defined(_WINDOWS)
        WriteTrafficSample("stop");
#endif
        network.Shutdown();
        lastNetworkEvent = {};
        state = SessionState::Idle;
        ResetHandshake();
    }

    protocol::PlayerSlot CSessionMgr::GetLocalPlayerId() const
    {
        if (sessionId == 0)
            return protocol::INVALID_PLAYER_SLOT;

        return IsHost() ? protocol::PlayerSlot{ 0 } : clientSlot;
    }

    net::SendResult CSessionMgr::EnqueueSend(net::Channel channel, const protocol::Message& message)
    {
        if (state != SessionState::Started)
            return net::SendResult::NotRunning;

        TransportType transport;

        if (channel == net::Channel::Tcp)
            transport = TransportType::TCP;
        else if (channel == net::Channel::Udp)
            transport = TransportType::UDP;
        else
            return net::SendResult::InvalidRequest;

        // 상태 메시지는 한 조각이어도 배치 API를 사용한다.
        if (message.header.type == protocol::MessageType::STATE_SNAPSHOT)
            return net::SendResult::InvalidRequest;

        if (!IsGameMessageAllowed(role, transport, message))
            return net::SendResult::InvalidRequest;

        const auto result = network.EnqueueSend(channel, message);

#if defined(_DEBUG) && defined(LOG_EVENT)
        if (IsHost() && result == net::SendResult::Queued)
            LogGameEvent("[HOST] QUEUED", message);
#endif

        return result;
    }

    net::SendResult CSessionMgr::EnqueueSnapshotBatch(const net::SnapshotBatch& batch)
    {
        if (state != SessionState::Started)
            return net::SendResult::NotRunning;

        if (!IsHost() || batch.parts.empty())
            return net::SendResult::InvalidRequest;

        for (const auto& part : batch.parts)
        {
            if (part.header.type != protocol::MessageType::STATE_SNAPSHOT ||
                !IsGameMessageAllowed(role, TransportType::UDP, part))
            {
                return net::SendResult::InvalidRequest;
            }
        }

        // 조각 수·크기·틱 일치·중복 객체·큐 용량 검사는 기존 구현에 위임한다.
        return network.EnqueueSnapshotBatch(batch);
    }

    net::SendResult CSessionMgr::SendPlayerInput(std::uint8_t moveBits, std::uint8_t fireHeld)
    {
        if (state != SessionState::Started)
            return net::SendResult::NotRunning;

        if (IsHost())
            return net::SendResult::InvalidRequest;

        protocol::PlayerInputPayload input{};
        input.playerId = GetLocalPlayerId();
        input.moveBits = moveBits;
        input.fireHeld = fireHeld;
        input.inputSequence = ++playerInputSequence;

        protocol::Message message{};
        message.header.type = protocol::MessageType::PLAYER_INPUT;
        message.header.sessionId = sessionId;
        message.header.sequence = input.inputSequence;
        message.payload = input;

        return EnqueueSend(net::Channel::Udp, message);
    }

    net::SendResult CSessionMgr::SendSpawn(const protocol::SpawnPayload& spawn, std::uint32_t hostTick)
    {
        protocol::Message message{};
        message.header.type = protocol::MessageType::SPAWN;
        message.header.sessionId = sessionId;
        message.header.sequence = spawn.eventId;
        message.header.hostTick = hostTick;
        message.payload = spawn;

        return EnqueueSend(net::Channel::Tcp, message);
    }

    net::SendResult CSessionMgr::SendSnapshot(std::span<const protocol::ObjectStateRecord> states, std::uint32_t hostTick)
    {
        if (state != SessionState::Started)
            return net::SendResult::NotRunning;

        if (!IsHost())
            return net::SendResult::InvalidRequest;

        constexpr std::size_t objectsPerPart = protocol::MAX_SNAPSHOT_OBJECTS_PER_PACKET;
        constexpr std::size_t maxObjects = objectsPerPart * net::MAX_SNAPSHOT_PARTS_PER_BATCH;

        if (states.size() > maxObjects)
            return net::SendResult::TooLarge;

        const std::size_t partCount = states.empty() ? 1 : (states.size() + objectsPerPart - 1) / objectsPerPart;

        try
        {
            net::SnapshotBatch batch{};
            batch.parts.reserve(partCount);

            for (std::size_t partIndex = 0; partIndex < partCount; ++partIndex)
            {
                protocol::StateSnapshotPayload snapshot{};
                snapshot.snapshotTick = hostTick;
                snapshot.partIndex = static_cast<std::uint8_t>(partIndex);
                snapshot.partCount = static_cast<std::uint8_t>(partCount);

                if (!states.empty())
                {
                    const std::size_t offset = partIndex * objectsPerPart;
                    const std::size_t count = (std::min)(objectsPerPart, states.size() - offset);
                    const auto part = states.subspan(offset, count);
                    snapshot.objects.assign(part.begin(), part.end());
                }

                protocol::Message message{};
                message.header.type = protocol::MessageType::STATE_SNAPSHOT;
                message.header.sessionId = sessionId;
                message.header.sequence = hostTick;
                message.header.hostTick = hostTick;
                message.payload = std::move(snapshot);

                batch.parts.push_back(std::move(message));
            }

            return EnqueueSnapshotBatch(batch);
        }
        catch (const std::bad_alloc&)
        {
            return net::SendResult::NoMemory;
        }
    }

    bool CSessionMgr::TryReceiveGame(ReceivedMessage& out)
    {
        if (state != SessionState::Started || gameReceiveQueue.empty())
            return false;

        out = std::move(gameReceiveQueue.front());
        gameReceiveQueue.pop_front();

        return true;
    }

    template<typename Payload>
    bool CSessionMgr::TryReceiveGamePayload(Payload& out, protocol::PacketHeader* outHeader, std::uint64_t* outReceivedTimeMs)
    {
        if (state != SessionState::Started || gameReceiveQueue.empty())
            return false;

        auto& received = gameReceiveQueue.front();
        auto* payload = std::get_if<Payload>(&received.message.payload);

        if (!payload)
            return false;

        out = std::move(*payload);

        if (outHeader)
            *outHeader = received.message.header;

        if (outReceivedTimeMs)
            *outReceivedTimeMs = received.receivedTimeMs;

        gameReceiveQueue.pop_front();
        return true;
    }

    bool CSessionMgr::TryReceivePlayerInput(protocol::PlayerInputPayload& outInput, std::uint64_t& outReceivedTimeMs)
    {
        if (!IsHost())
            return false;

        return TryReceiveGamePayload(outInput, nullptr, &outReceivedTimeMs);
    }

    bool CSessionMgr::TryReceiveSpawn(protocol::SpawnPayload& out, protocol::PacketHeader& outHeader) {
        if (IsHost())
            return false;

        return TryReceiveGamePayload(out, &outHeader, nullptr);
    }

    bool CSessionMgr::TryReceiveDespawn(protocol::DespawnPayload& out, protocol::PacketHeader& outHeader) {
        if (IsHost())
            return false;

        return TryReceiveGamePayload(out, &outHeader, nullptr);
    }

    bool CSessionMgr::TryReceiveCombatEvent(protocol::CombatEventPayload& out, protocol::PacketHeader& outHeader) {
        if (IsHost())
            return false;

        return TryReceiveGamePayload(out, &outHeader, nullptr);
    }

    bool CSessionMgr::TryReceiveSnapshot(protocol::StateSnapshotPayload& out, protocol::PacketHeader& outHeader) {
        if (IsHost())
            return false;

        return TryReceiveGamePayload(out, &outHeader, nullptr);
    }

    bool CSessionMgr::TryReceiveResult(protocol::ResultPayload& out, protocol::PacketHeader& outHeader) {
        if (IsHost())
            return false;

        return TryReceiveGamePayload(out, &outHeader, nullptr);
    }

    bool CSessionMgr::IsGameMessageAllowed(NetworkRole senderRole, TransportType transport, const protocol::Message& message) const
    {
        if (sessionId == 0 || message.header.sessionId != sessionId || message.header.roundId != 1)
        {
            return false;
        }

        using protocol::MessageType;

        if (senderRole == NetworkRole::Client)
        {
            if (transport != TransportType::UDP || message.header.type != MessageType::PLAYER_INPUT)
            {
                return false;
            }

            const auto* input = std::get_if<protocol::PlayerInputPayload>(&message.payload);

            return input && input->playerId == clientSlot && message.header.hostTick == 0;
        }

        if (senderRole != NetworkRole::Host)
            return false;

        switch (message.header.type)
        {
        case MessageType::STATE_SNAPSHOT:
            return transport == TransportType::UDP &&
                std::holds_alternative<protocol::StateSnapshotPayload>(message.payload);

        case MessageType::SPAWN:
            return transport == TransportType::TCP &&
                std::holds_alternative<protocol::SpawnPayload>(message.payload);

        case MessageType::DESPAWN:
            return transport == TransportType::TCP &&
                std::holds_alternative<protocol::DespawnPayload>(message.payload);

        case MessageType::COMBAT_EVENT:
            return transport == TransportType::TCP &&
                std::holds_alternative<protocol::CombatEventPayload>(message.payload);

        case MessageType::RESULT:
            return transport == TransportType::TCP &&
                std::holds_alternative<protocol::ResultPayload>(message.payload);

        default:
            return false;
        }
    }

    void CSessionMgr::HandleGameMessage(ReceivedMessage received)
    {
        const NetworkRole senderRole = IsHost() ? NetworkRole::Client : NetworkRole::Host;
        const auto& message = received.message;
        const bool isHeartbeat = message.header.type == protocol::MessageType::HEARTBEAT;

        if (isHeartbeat)
        {
            if (state != SessionState::Started ||
                received.transport != TransportType::TCP || sessionId == 0 ||
                message.header.sessionId != sessionId || message.header.roundId != 1 ||
                !std::holds_alternative<protocol::HeartbeatPayload>(message.payload))
            {
                return;
            }
        }
        else if (!IsGameMessageAllowed(senderRole, received.transport, message))
            return;

        const sockaddr_in& expectedPeer = received.transport == TransportType::UDP ? peerUdpAddress : peerTcpAddress;

        if (expectedPeer.sin_family != AF_INET ||
            expectedPeer.sin_port == 0 ||
            received.sender.sin_family != AF_INET ||
            received.sender.sin_addr.s_addr != expectedPeer.sin_addr.s_addr ||
            received.sender.sin_port != expectedPeer.sin_port)
        {
            return;
        }

        if (state == SessionState::Started && received.receivedTimeMs > lastValidReceiveMs)
            lastValidReceiveMs = received.receivedTimeMs;

        if (isHeartbeat)
            return;

        const auto eventId = GetGameEventId(message);

        if (eventId != 0 && acceptedEventIds.contains(eventId))
            return;

        int error = WSAENOBUFS;

        if (gameReceiveQueue.size() < net::MAX_RECV_QUEUE_ENTRIES)
        {
            bool queued = false;

            try
            {
                if (eventId != 0)
                    acceptedEventIds.insert(eventId);

                gameReceiveQueue.push_back(std::move(received));
                queued = true;
            }
            catch (const std::bad_alloc&)
            {
                if (eventId != 0)
                    acceptedEventIds.erase(eventId);

                error = WSA_NOT_ENOUGH_MEMORY;
            }

            if (queued)
            {
#if defined(_DEBUG) && defined(LOG_EVENT)
                if (!IsHost() && eventId != 0)
                    LogGameEvent("[CLIENT] ACCEPTED", gameReceiveQueue.back().message);
#endif
                return;
            }
        }

        // 큐 포화나 메모리 부족을 조용히 무시하지 않는다.
        lastNetworkEvent = NetworkEvent{
            NetworkEventType::Error,
            expectedPeer,
            error,
            protocol::CodecError::NONE
        };

#if defined(_DEBUG) && defined(_WINDOWS)
        WriteTrafficSample("game_receive_error", &lastNetworkEvent);
#endif

        state = SessionState::Failed;
        gameReceiveQueue.clear();
        network.Shutdown();
    }

#if defined(_DEBUG) && defined(_WINDOWS)
    void CSessionMgr::StartTrafficLog(std::uint64_t nowMs)
    {
        trafficLog = {};
        trafficLog.active = true;
        trafficLog.startedMs = nowMs;
        trafficLog.lastSampleMs = nowMs;
        trafficLog.start = network.ReadTrafficStats();
        trafficLog.previous = trafficLog.start;

        WriteEngineNetworkLog(
            IsHost() ? "[HOST] NET_START" : "[CLIENT] NET_START",
            " sessionId=", sessionId,
            " startHostTick=", startInfo.startHostTick);
    }

    void CSessionMgr::WriteTrafficSample( const char* endReason, const NetworkEvent* event)
    {
        if (!trafficLog.active)
            return;

        const auto nowMs = NowMs();
        const auto intervalMs = nowMs - trafficLog.lastSampleMs;
        if (!endReason && intervalMs < 1'000)
            return;

        const auto stats = network.ReadTrafficStats();
        const auto* roleText = IsHost() ? "[HOST]" : "[CLIENT]";
        const auto elapsedMs = nowMs - trafficLog.startedMs;

        ++trafficLog.samples;
        trafficLog.sendQueueSum += stats.sendQueue;
        trafficLog.receiveQueueSum += stats.receiveQueue;
        trafficLog.maxSendQueue = (std::max)(trafficLog.maxSendQueue, stats.sendQueue);
        trafficLog.maxReceiveQueue = (std::max)(trafficLog.maxReceiveQueue, stats.receiveQueue);
        trafficLog.maxUdpBytes = (std::max)(trafficLog.maxUdpBytes, stats.maxUdpBytes);

        if (endReason)
        {
            trafficLog.active = false;

            WriteEngineNetworkLog(
                roleText, " NET_SUMMARY",
                " sessionId=", sessionId,
                " reason=", endReason,
                " elapsedMs=", elapsedMs,
                " tcpTxB=", stats.tcpTxBytes - trafficLog.start.tcpTxBytes,
                " tcpRxB=", stats.tcpRxBytes - trafficLog.start.tcpRxBytes,
                " udpTxB=", stats.udpTxBytes - trafficLog.start.udpTxBytes,
                " udpRxB=", stats.udpRxBytes - trafficLog.start.udpRxBytes,
                " maxUdpB=", trafficLog.maxUdpBytes,
                " samples=", trafficLog.samples,
                " avgSendQueue=", static_cast<double>(trafficLog.sendQueueSum) / trafficLog.samples,
                " avgReceiveQueue=", static_cast<double>(trafficLog.receiveQueueSum) / trafficLog.samples,
                " maxSendQueue=", trafficLog.maxSendQueue,
                " maxReceiveQueue=", trafficLog.maxReceiveQueue,
                " lastSendQueue=", stats.sendQueue,
                " lastReceiveQueue=", stats.receiveQueue,
                " socketError=", event ? event->socketError : 0,
                " codecError=", event ? static_cast<int>(event->codecError) : 0);
            return;
        }

        WriteEngineNetworkLog(
            roleText, " NET_STATS",
            " sessionId=", sessionId,
            " elapsedMs=", elapsedMs,
            " intervalMs=", intervalMs,
            " tcpTxB=", stats.tcpTxBytes - trafficLog.previous.tcpTxBytes,
            " tcpRxB=", stats.tcpRxBytes - trafficLog.previous.tcpRxBytes,
            " udpTxB=", stats.udpTxBytes - trafficLog.previous.udpTxBytes,
            " udpRxB=", stats.udpRxBytes - trafficLog.previous.udpRxBytes,
            " sharedSendQueue=", stats.sendQueue,
            " sharedReceiveQueue=", stats.receiveQueue);

        trafficLog.previous = stats;
        trafficLog.lastSampleMs = nowMs;
    }
#endif
}
