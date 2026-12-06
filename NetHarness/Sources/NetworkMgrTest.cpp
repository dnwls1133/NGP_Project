#include "NetworkMgrTest.h"

#include "../../Game/Sources/Define.h"
#include "../../Game/Sources/CNetworkMgr.h"
#include "../../Game/Sources/CSessionMgr.h"
#include "../../Shared/SendContract.h"
#include "TcpTestSupport.h"
#include "GameFlowTest.h"
#include "SessionDataTest.h"

#include <ws2tcpip.h>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>
#include <set>

namespace network
{
    struct SnapshotBatchTestAccess
    {
        template<typename Test>
        static bool WithLocalPeers(Test&& test)
        {
            CNetworkMgr host;
            CNetworkMgr client;
            return std::forward<Test>(test)(host, client);
        }

        static std::size_t CountReceived(CNetworkMgr& mgr, protocol::MessageType type, std::uint32_t sessionId)
        {
            std::lock_guard lock(mgr.receiveMutex);
            return static_cast<std::size_t>(std::count_if(mgr.recvQueue.begin(), mgr.recvQueue.end(),
                [type, sessionId](const ReceivedMessage& received) {
                    return received.message.header.type == type && received.message.header.sessionId == sessionId;
                }));
        }

        template<typename Test>
        static bool WithConnectedHost(Test&& test)
        {
            CNetworkMgr mgr;
            return PrepareConnectedHost(mgr) && std::forward<Test>(test)(mgr);
        }

        static bool PrepareConnectedHost(CNetworkMgr& mgr)
        {
            mgr.config.role = NetworkRole::Host;
            mgr.ResetReceiveStateForStart();
            mgr.stopRequested.store(false);
            mgr.netState.store(NetworkState::Connected);

            sockaddr_in peer{};
            peer.sin_family = AF_INET;
            peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            peer.sin_port = htons(40001);

            return mgr.SetUdpPeer(peer) == NetworkResult::Success;
        }

        static void RecordReceiveOverflow(CNetworkMgr& mgr)
        {
            mgr.RequestStopOnReceiveOverflow();
        }

        static std::optional<net::SnapshotBatch> PeekPending(CNetworkMgr& mgr)
        {
            std::lock_guard lock(mgr.sendMutex);

            if (!mgr.pendingSnapshotBatch)
                return std::nullopt;

            return mgr.pendingSnapshotBatch->batch;
        }

        static std::vector<SendRequest> PeekSendRequests(CNetworkMgr& mgr)
        {
            std::lock_guard lock(mgr.sendMutex);
            return { mgr.sendRequestQueue.begin(), mgr.sendRequestQueue.end() };
        }

        static std::optional<net::SnapshotBatch> TakePending(CNetworkMgr& mgr)
        {
            std::lock_guard lock(mgr.sendMutex);
            auto pending = mgr.TakePendingSnapshotBatchLocked();

            if (!pending)
                return std::nullopt;

            return std::move(pending->batch);
        }

        static bool CheckWouldBlockRetry(CNetworkMgr& mgr, const net::SnapshotBatch& batch)
        {
            if (batch.parts.size() != 2 || mgr.EnqueueSnapshotBatch(batch) != net::SendResult::Queued)
                return false;

            std::optional<CNetworkMgr::PendingSnapshotBatch> pending;
            {
                std::lock_guard lock(mgr.sendMutex);
                pending = mgr.TakePendingSnapshotBatchLocked();
            }

            if (!pending)
                return false;

            CNetworkMgr::ActiveSnapshotBatch active{ std::move(*pending), 0, {} };
            std::vector<std::uint8_t> attempts;
            std::vector<std::uint8_t> sentParts;
            std::vector<std::uint8_t> blockedBytes;

            const auto sendPart = [&](SOCKET, const sockaddr_in&, const std::vector<std::uint8_t>& bytes) -> int {
                protocol::Message decoded{};
                if (protocol::CPacketCodec::Decode(bytes, decoded) != protocol::CodecError::NONE)
                    return WSAEINVAL;

                const auto* part = std::get_if<protocol::StateSnapshotPayload>(&decoded.payload);

                if (!part || part->partIndex >= batch.parts.size() || decoded != batch.parts[part->partIndex])
                    return WSAEINVAL;

                attempts.push_back(part->partIndex);

                if (part->partIndex == 1)
                {
                    if (blockedBytes.empty())
                    {
                        blockedBytes = bytes;
                        return WSAEWOULDBLOCK;
                    }

                    if (bytes != blockedBytes)
                        return WSAEINVAL;
                }

                sentParts.push_back(part->partIndex);
                return 0;
                };

            mgr.FlushSnapshotBatch(active, sendPart);

            if (active.nextPart != 1 || blockedBytes.empty() ||
                active.encodedPart != blockedBytes || mgr.stopRequested.load() ||
                attempts != std::vector<std::uint8_t>{ 0, 1 } ||
                sentParts != std::vector<std::uint8_t>{ 0 })
            {
                return false;
            }

            mgr.FlushSnapshotBatch(active, sendPart);

            NetworkEvent event{};

            return active.nextPart == batch.parts.size() && active.encodedPart.empty()
                && attempts == std::vector<std::uint8_t>{ 0, 1, 1 }
            && sentParts == std::vector<std::uint8_t>{ 0, 1 }
            && !mgr.stopRequested.load() && !mgr.TryPopEvent(event);
        }

        struct SendByteTotals
        {
            std::uint64_t tcpBytes = 0;
            std::uint64_t snapshotUdpBytes = 0;
        };

        static void InstallSendMeasurement(CNetworkMgr& mgr, SendByteTotals& totals)
        {
            mgr.tcpSendOverride = [&totals](SOCKET socket, const char* data, int size) -> int {
                const int sent = send(socket, data, size, 0);
                if (sent > 0)
                    totals.tcpBytes += static_cast<std::uint64_t>(sent);

                return sent;
                };

            mgr.snapshotSendOverride = [&totals](
                SOCKET socket, const sockaddr_in& destination,
                const std::vector<std::uint8_t>& bytes) -> int {
                    const int error = CNetworkMgr::SendSnapshotPart(socket, destination, bytes);
                    if (error == 0)
                        totals.snapshotUdpBytes += bytes.size();

                    return error;
                };
        }

        static void InstallStopTestSender(CNetworkMgr& mgr, bool udp, std::atomic<bool>& paused)
        {
            if (udp)
            {
                mgr.snapshotSendOverride = [&paused, firstSent = false](SOCKET sock, const sockaddr_in& destination, const std::vector<std::uint8_t>& bytes) mutable -> int {
                    if (!firstSent)
                    {
                        const int error = CNetworkMgr::SendSnapshotPart(sock, destination, bytes);
                        firstSent = error == 0;
                        return error;
                    }

                    paused.store(true);
                    return WSAEWOULDBLOCK;
                    };
                return;
            }

            mgr.tcpSendOverride = [&mgr, &paused](SOCKET sock, const char* data, int size) -> int {
                if (mgr.tcpSendOffset == 0)
                    return send(sock, data, (std::min)(size, 10), 0);

                paused.store(true);
                WSASetLastError(WSAEWOULDBLOCK);
                return SOCKET_ERROR;
                };
        }

        static void ClearSendOverrides(CNetworkMgr& mgr)
        {
            mgr.tcpSendOverride = {};
            mgr.snapshotSendOverride = {};
        }

        static std::pair<std::size_t, std::size_t> ReadSharedQueueSizes(CNetworkMgr& mgr)
        {
            std::size_t sendCount = 0;
            std::size_t receiveCount = 0;

            {
                std::lock_guard lock(mgr.sendMutex);

                sendCount = mgr.sendRequestQueue.size();

                if (mgr.pendingSnapshotBatch)
                    sendCount += mgr.pendingSnapshotBatch->batch.parts.size();
            }

            {
                std::lock_guard lock(mgr.receiveMutex);

                receiveCount =
                    mgr.recvQueue.size() + mgr.networkEventQueue.size();
            }

            return { sendCount, receiveCount };
        }
    };
}

namespace network_mgr_test
{
    namespace
    {
        using namespace std::chrono_literals;
        using network::CNetworkMgr;
        using network::NetworkEvent;
        using network::NetworkEventType;
        using network::NetworkResult;
        using network::ReceivedMessage;
        using network::TransportType;
        using protocol::Message;
        using protocol::MessageType;

        enum class PollResult { Pending, Passed, Failed };

        constexpr std::uint32_t QUEUE_TEST_BATCH_SIZE = 64;
        constexpr std::uint32_t QUEUE_TEST_BATCH_COUNT = 32;
        constexpr std::uint32_t QUEUE_TEST_MESSAGE_COUNT = QUEUE_TEST_BATCH_SIZE * QUEUE_TEST_BATCH_COUNT;

        constexpr std::uint8_t CONCURRENT_PART_COUNT = 16;
        constexpr int CONCURRENT_BATCH_BURST = 8;
        constexpr std::uint32_t CONCURRENT_MAX_TICK = 10'000;
        constexpr std::uint32_t CONCURRENT_FINAL_TICK = CONCURRENT_MAX_TICK + 1;

        struct ConcurrentStatistics
        {
            std::uint32_t nextSnapshotTick = 0;

            std::size_t acceptedBatches = 0;
            std::size_t replacedBatches = 0;
            std::size_t queueFull = 0;

            std::size_t maxSharedSend = 0;
            std::size_t maxSharedReceive = 0;
            std::chrono::steady_clock::time_point queueStartedAt = std::chrono::steady_clock::now();
            std::chrono::steady_clock::time_point lastQueueLogAt = queueStartedAt;
            std::set<std::pair<std::uint32_t, std::uint8_t>> receivedParts;
        };

        template<typename Poll>
        bool WaitFor(const char* step, std::chrono::milliseconds timeout, Poll poll)
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;

            while (std::chrono::steady_clock::now() < deadline)
            {
                const auto result = poll();

                if (result == PollResult::Passed)
                {
                    std::cout << "[PASS] " << step << '\n';
                    return true;
                }

                if (result == PollResult::Failed)
                {
                    std::cerr << "[FAIL] " << step << '\n';
                    return false;
                }

                std::this_thread::sleep_for(5ms);
            }

            std::cerr << "[FAIL] " << step << " timeout\n";
            return false;
        }

        PollResult UnexpectedEvent(const NetworkEvent& event)
        {
            std::cerr << "  event=" << static_cast<int>(event.type)
                << ", socketError=" << event.socketError
                << ", codecError=" << static_cast<int>(event.codecError) << '\n';

            return PollResult::Failed;
        }

        bool ExpectNoUdpAck(CNetworkMgr& mgr)
        {
            const auto deadline = std::chrono::steady_clock::now() + 1s;

            while (std::chrono::steady_clock::now() < deadline)
            {
                NetworkEvent event{};
                if (mgr.TryPopEvent(event))
                {
                    UnexpectedEvent(event);
                    return false;
                }

                ReceivedMessage received{};
                if (mgr.TryReceive(received) && received.message.header.type == MessageType::UDP_ACK)
                {
                    std::cerr << "[FAIL] Host replied to wrong-token UDP_REGISTER\n";
                    return false;
                }

                std::this_thread::sleep_for(5ms);
            }

            std::cout << "[PASS] No UDP_ACK for wrong token\n";
            return true;
        }

        bool WaitEvent(CNetworkMgr& mgr, NetworkEventType expected, NetworkEvent& out, const char* step, std::chrono::milliseconds timeout = 5s)
        {
            return WaitFor(step, timeout, [&]
                {
                    if (!mgr.TryPopEvent(out))
                        return PollResult::Pending;

                    if (out.type != expected)
                        return UnexpectedEvent(out);

                    return PollResult::Passed;
                });
        }

        bool RunHeartbeatPhase(network::CSessionMgr& session, SessionHeartbeatTest mode)
        {
            using Clock = std::chrono::steady_clock;
            using network::SessionState;

            const auto idleDeadline = Clock::now() + 6s;

            while (Clock::now() < idleDeadline)
            {
                session.Update();

                if (session.GetState() != SessionState::Started)
                {
                    std::cerr << "[FAIL] Session disconnected during idle test\n";
                    return false;
                }

                std::this_thread::sleep_for(5ms);
            }

            std::cout << "[PASS] Idle session stayed Started for 6 seconds\n";

            if (mode == SessionHeartbeatTest::Silent)
            {
                std::cout << "[TEST] Pausing session updates with TCP socket open\n";

                // 통신 스레드는 유지하고, 새 heartbeat를 만드는 Update만 멈춘다.
                NetworkEvent event{};
                return WaitEvent(*CNetworkMgr::GetInst(), NetworkEventType::Disconnected, event, "Observer closed the TCP connection", 8s);
            }

            const auto observeStarted = Clock::now();

            return WaitFor("Peer heartbeat timeout detected", 8s, [&]
                {
                    session.Update();

                    if (session.GetState() == SessionState::Started)
                        return PollResult::Pending;

                    const auto& event = session.GetLastNetworkEvent();
                    const auto elapsed = Clock::now() - observeStarted;

                    std::cout << "[TEST] Elapsed since observation began: " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms, socketError=" << event.socketError << '\n';

                    if (session.GetState() != SessionState::Disconnected || event.type != NetworkEventType::Disconnected ||
                        event.socketError != WSAETIMEDOUT || elapsed < 3s)
                    {
                        return PollResult::Failed;
                    }

                    return PollResult::Passed;
                });
        }

        bool WaitForSessionState(network::CSessionMgr& session, network::SessionState expected, const char* step, std::chrono::milliseconds timeout)
        {
            using network::SessionState;

            return WaitFor(step, timeout, [&session, expected]
                {
                    session.Update();
                    const auto state = session.GetState();

                    if (state == expected)
                        return PollResult::Passed;

                    if (state == SessionState::Failed || state == SessionState::Rejected || state == SessionState::Disconnected)
                    {
                        const auto& event = session.GetLastNetworkEvent();
                        std::cerr << "  sessionState=" << static_cast<int>(state) << ", socketError=" << event.socketError << ", codecError=" << static_cast<int>(event.codecError) << '\n';

                        return PollResult::Failed;
                    }

                    return PollResult::Pending;
                });
        }

        bool CheckSessionConnectionRefused(network::CSessionMgr& session, unsigned short udpPort)
        {
            using network::SessionState;

            constexpr unsigned short CLOSED_TCP_PORT = 40002;

            const auto started = session.StartClient("127.0.0.1", CLOSED_TCP_PORT, udpPort);
            if (started != network::NetworkResult::Success)
            {
                std::cerr << "[FAIL] StartClient did not accept the connection request\n";
                return false;
            }

            const bool failed = WaitForSessionState(session, SessionState::Failed, "Client entered Failed", std::chrono::seconds(7));

            const auto event = session.GetLastNetworkEvent();
            session.Stop();

            if (!failed)
                return false;

            if (event.type != NetworkEventType::Error || event.socketError != WSAECONNREFUSED)
            {
                std::cerr << "[FAIL] Expected connection refused, socketError=" << event.socketError << '\n';
                return false;
            }

            if (session.GetState() != SessionState::Idle)
            {
                std::cerr << "[FAIL] Session did not return to Idle after Stop\n";
                return false;
            }

            std::cout << "[PASS] Connection refused and session returned to Idle\n";
            return true;
        }

        bool Receive(CNetworkMgr& mgr, TransportType transport, const Message& expected, const sockaddr_in& expectedSender, bool checkPort, const char* step, ReceivedMessage& out)
        {
            return WaitFor(step, 5s, [&]
                {
                    NetworkEvent event{};

                    if (mgr.TryPopEvent(event))
                        return UnexpectedEvent(event);

                    if (!mgr.TryReceive(out))
                        return PollResult::Pending;

                    const bool addressMatches =
                        out.sender.sin_family == AF_INET &&
                        out.sender.sin_addr.s_addr == expectedSender.sin_addr.s_addr &&
                        out.sender.sin_port != 0 &&
                        (!checkPort || out.sender.sin_port == expectedSender.sin_port);

                    if (out.transport != transport || !addressMatches || out.message != expected)
                    {
                        std::cerr << "  transport, sender or message mismatch"
                            << ", expected type=" << static_cast<int>(expected.header.type)
                            << ", actual type=" << static_cast<int>(out.message.header.type)
                            << '\n';
                        return PollResult::Failed;
                    }

                    return PollResult::Passed;
                });
        }

        bool CheckRequest(NetworkResult result, const char* step)
        {
            if (result == NetworkResult::Success)
                return true;

            std::cerr << "[FAIL] " << step << ", result=" << static_cast<int>(result) << '\n';
            return false;
        }

        bool CheckQueued(net::SendResult result, const char* step)
        {
            if (result == net::SendResult::Queued)
                return true;

            std::cerr << "[FAIL] " << step << ", sendResult=" << static_cast<int>(result) << '\n';
            return false;
        }

        template<typename Payload>
        Message MakeMessage(MessageType type, Payload payload, std::uint32_t totalBytes, std::uint32_t sessionId, std::uint32_t sequence)
        {
            Message message{};
            message.header.type = type;
            message.header.totalBytes = totalBytes;
            message.header.sessionId = sessionId;
            message.header.sequence = sequence;
            message.payload = std::move(payload);
            return message;
        }

        Message MakeQueueHeartbeat(std::uint32_t sequence)
        {
            return MakeMessage(MessageType::HEARTBEAT, protocol::HeartbeatPayload{}, static_cast<std::uint32_t>(protocol::HEADER_BYTES), 1, sequence);
        }

        bool RunQueueSender(CNetworkMgr& mgr, const sockaddr_in& peer)
        {
            for (std::uint32_t first = 1; first <= QUEUE_TEST_MESSAGE_COUNT; first += QUEUE_TEST_BATCH_SIZE)
            {
                const std::uint32_t last = first + QUEUE_TEST_BATCH_SIZE - 1;

                for (std::uint32_t sequence = first; sequence <= last; ++sequence)
                {
                    const auto result = mgr.EnqueueSend(net::Channel::Tcp, MakeQueueHeartbeat(sequence));

                    if (result != net::SendResult::Queued)
                    {
                        std::cerr << "[FAIL] EnqueueSend sequence=" << sequence << ", result=" << static_cast<int>(result) << '\n';
                        return false;
                    }
                }

                ReceivedMessage reply{};
                if (!Receive(mgr, TransportType::TCP, MakeQueueHeartbeat(last), peer, true, "Queue batch acknowledged", reply))
                    return false;
            }

            std::cout << "[PASS] queued=" << QUEUE_TEST_MESSAGE_COUNT << '\n';
            return true;
        }

        bool RunQueueReceiver(CNetworkMgr& mgr, const sockaddr_in& peer)
        {
            std::uint32_t expectedSequence = 1;

            for (std::uint32_t first = 1; first <= QUEUE_TEST_MESSAGE_COUNT; first += QUEUE_TEST_BATCH_SIZE)
            {
                const std::uint32_t last = first + QUEUE_TEST_BATCH_SIZE - 1;

                if (!WaitFor("Queue batch received in order", 5s, [&] {

                    NetworkEvent event{};
                    if (mgr.TryPopEvent(event))
                        return UnexpectedEvent(event);

                    ReceivedMessage received{};

                    while (expectedSequence <= last && mgr.TryReceive(received))
                    {
                        const auto expected = MakeQueueHeartbeat(expectedSequence);
                        const bool senderMatches =
                            received.sender.sin_family == peer.sin_family &&
                            received.sender.sin_addr.s_addr == peer.sin_addr.s_addr &&
                            received.sender.sin_port == peer.sin_port;

                        if (received.transport != TransportType::TCP || !senderMatches || received.message != expected)
                        {
                            std::cerr << "[FAIL] Message mismatch, expected sequence=" << expectedSequence << ", actual sequence=" << received.message.header.sequence << '\n';
                            return PollResult::Failed;
                        }

                        ++expectedSequence;
                    }

                    if (expectedSequence > last)
                        return PollResult::Passed;

                    return PollResult::Pending;
                    }))
                {
                    return false;
                }

                if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, MakeQueueHeartbeat(last)), "Queue batch ACK"))
                    return false;
            }

            NetworkEvent event{};
            if (!WaitEvent(mgr, NetworkEventType::Disconnected, event, "Client disconnected"))
                return false;

            ReceivedMessage extra{};
            if (mgr.TryReceive(extra))
            {
                std::cerr << "[FAIL] Extra message, sequence=" << extra.message.header.sequence << '\n';
                return false;
            }

            std::cout << "[PASS] received=" << expectedSequence - 1 << '\n';
            return true;
        }

        net::SnapshotBatch MakeSnapshotBatch(std::uint32_t tick, std::uint8_t partCount = 2, std::uint32_t sessionId = 1000)
        {
            constexpr auto TOTAL_BYTES = static_cast<std::uint32_t>(protocol::HEADER_BYTES + protocol::SNAPSHOT_HEADER_BYTES + protocol::OBJECT_STATE_RECORD_BYTES);

            net::SnapshotBatch batch;

            for (std::uint8_t index = 0; index < partCount; ++index)
            {
                protocol::ObjectStateRecord object{};
                object.objectId = static_cast<std::uint32_t>(index) + 1;
                object.pos.x = static_cast<std::int32_t>(tick * 100 + index);
                object.hp = 100;
                object.maxHp = 100;

                protocol::StateSnapshotPayload payload{};
                payload.snapshotTick = tick;
                payload.partIndex = index;
                payload.partCount = partCount;
                payload.objects.push_back(object);

                auto message = MakeMessage(MessageType::STATE_SNAPSHOT, std::move(payload), TOTAL_BYTES, sessionId, tick * partCount + index);
                message.header.hostTick = tick;

                batch.parts.push_back(std::move(message));
            }

            return batch;
        }

        Message MakeConcurrentHeartbeat(std::uint32_t sessionId, std::uint32_t sequence)
        {
            return MakeMessage(MessageType::HEARTBEAT, protocol::HeartbeatPayload{}, static_cast<std::uint32_t>(protocol::HEADER_BYTES), sessionId, sequence);
        }

        bool ObserveConcurrentQueues(CNetworkMgr& mgr, ConcurrentStatistics& statistics, const char* sampleName = nullptr)
        {
            const auto [sendCount, receiveCount] = network::SnapshotBatchTestAccess::ReadSharedQueueSizes(mgr);

            statistics.maxSharedSend = (std::max)(statistics.maxSharedSend, sendCount);
            statistics.maxSharedReceive = (std::max)(statistics.maxSharedReceive, receiveCount);

            if (sendCount > net::MAX_SEND_QUEUE_ENTRIES || receiveCount > net::MAX_RECV_QUEUE_ENTRIES)
            {
                std::cerr << "[FAIL] Shared queue limit exceeded" << ", send=" << sendCount << ", receive=" << receiveCount << '\n';

                return false;
            }

            const auto now = std::chrono::steady_clock::now();
            if (sampleName != nullptr || now - statistics.lastQueueLogAt >= 250ms)
            {
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - statistics.queueStartedAt).count();

                std::cout << "[STATS] Shared queues"
                    << ", sample=" << (sampleName != nullptr ? sampleName : "periodic")
                    << ", elapsedMs=" << elapsedMs
                    << ", sendQueue=" << sendCount
                    << ", receiveQueue=" << receiveCount << '\n';

                statistics.lastQueueLogAt = now;
            }

            return true;
        }

        bool QueueConcurrentSnapshots(CNetworkMgr& mgr, std::uint32_t sessionId, ConcurrentStatistics& statistics)
        {
            for (int i = 0; i < CONCURRENT_BATCH_BURST; ++i)
            {
                if (statistics.nextSnapshotTick >= CONCURRENT_MAX_TICK)
                {
                    std::cerr << "[FAIL] Snapshot test iteration limit reached\n";
                    return false;
                }

                auto batch = MakeSnapshotBatch(++statistics.nextSnapshotTick, CONCURRENT_PART_COUNT, sessionId);

                const auto result = mgr.EnqueueSnapshotBatch(batch);

                if (result == net::SendResult::QueueFull)
                {
                    ++statistics.queueFull;
                    continue;
                }

                if (result != net::SendResult::Queued && result != net::SendResult::ReplacedPending)
                {
                    std::cerr << "[FAIL] Concurrent batch enqueue failed" << ", result=" << static_cast<int>(result) << '\n';

                    return false;
                }

                ++statistics.acceptedBatches;

                if (result == net::SendResult::ReplacedPending)
                    ++statistics.replacedBatches;

                // 등록 후 호출자의 원본을 바꿔도 내부 복사본은 유지되어야 한다.
                auto& firstPart = std::get<protocol::StateSnapshotPayload>(batch.parts.front().payload);

                firstPart.objects.front().pos.x = -123;

                if (!ObserveConcurrentQueues(mgr, statistics))
                    return false;
            }

            return true;
        }

        bool WaitForConcurrentAck(CNetworkMgr& mgr, const sockaddr_in& tcpPeer, std::uint32_t sessionId, std::uint32_t sequence, bool keepReplacing, ConcurrentStatistics& statistics)
        {
            const auto expected = MakeConcurrentHeartbeat(sessionId, sequence);

            return WaitFor("Q01 TCP acknowledged in order", 5s, [&] {
                if (!ObserveConcurrentQueues(mgr, statistics))
                    return PollResult::Failed;

                NetworkEvent event{};

                if (mgr.TryPopEvent(event))
                    return UnexpectedEvent(event);

                if (keepReplacing &&
                    !QueueConcurrentSnapshots(mgr, sessionId, statistics))
                {
                    return PollResult::Failed;
                }

                ReceivedMessage received{};

                if (!mgr.TryReceive(received))
                    return PollResult::Pending;

                const bool senderMatches =
                    received.sender.sin_family == tcpPeer.sin_family &&
                    received.sender.sin_addr.s_addr == tcpPeer.sin_addr.s_addr &&
                    received.sender.sin_port == tcpPeer.sin_port;

                if (received.transport != TransportType::TCP || !senderMatches || received.message != expected)
                {
                    std::cerr << "[FAIL] Concurrent ACK mismatch" << ", expected=" << sequence << ", actual=" << received.message.header.sequence << '\n';

                    return PollResult::Failed;
                }

                return PollResult::Passed;
                });
        }

        bool SendSnapshotBatchFixture(CNetworkMgr& mgr, std::uint32_t sessionId)
        {
            const auto first = MakeMessage(MessageType::HEARTBEAT, protocol::HeartbeatPayload{}, 32, sessionId, 101);
            const auto second = MakeMessage(MessageType::HEARTBEAT, protocol::HeartbeatPayload{}, 32, sessionId, 102);

            const auto batch = MakeSnapshotBatch(10, 2, sessionId);

            return CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, first), "Queue TCP E1")
                && CheckQueued(mgr.EnqueueSnapshotBatch(batch), "Queue snapshot batch")
                && CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, second), "Queue TCP E2");
        }

        bool ReceiveSnapshotBatchFixture(CNetworkMgr& mgr, const sockaddr_in& tcpPeer, const sockaddr_in& udpPeer, std::uint32_t sessionId)
        {
            const auto batch = MakeSnapshotBatch(10, 2, sessionId);
            std::vector<bool> seen(batch.parts.size(), false);
            std::size_t udpCount = 0;
            std::uint32_t tcpCount = 0;

            return WaitFor("TCP 2 messages and UDP 2 parts verified", 5s, [&] {
                NetworkEvent event{};
                if (mgr.TryPopEvent(event))
                    return UnexpectedEvent(event);

                ReceivedMessage received{};
                while (mgr.TryReceive(received))
                {
                    const auto& peer = received.transport == TransportType::TCP ? tcpPeer : udpPeer;
                    const auto& sender = received.sender;
                    if (sender.sin_family != peer.sin_family ||
                        sender.sin_addr.s_addr != peer.sin_addr.s_addr ||
                        sender.sin_port != peer.sin_port)
                    {
                        std::cerr << "[FAIL] Unexpected sender\n";
                        return PollResult::Failed;
                    }

                    if (received.transport == TransportType::TCP)
                    {
                        const auto expected = MakeMessage(MessageType::HEARTBEAT, protocol::HeartbeatPayload{}, 32, sessionId, 101 + tcpCount);

                        if (tcpCount >= 2 || received.message != expected)
                        {
                            std::cerr << "[FAIL] TCP message mismatch, expected sequence=" << 101 + tcpCount << ", actual=" << received.message.header.sequence << '\n';
                            return PollResult::Failed;
                        }

                        ++tcpCount;
                        continue;
                    }

                    const auto* part = std::get_if<protocol::StateSnapshotPayload>(&received.message.payload);
                    if (!part || part->partIndex >= batch.parts.size() ||
                        seen[part->partIndex] || received.message != batch.parts[part->partIndex])
                    {
                        std::cerr << "[FAIL] Invalid, duplicate or mismatched UDP snapshot part\n";
                        return PollResult::Failed;
                    }

                    seen[part->partIndex] = true;
                    ++udpCount;
                }

                return tcpCount == 2 && udpCount == batch.parts.size() ? PollResult::Passed : PollResult::Pending;
                });
        }

        bool RunActiveShutdownCase(CNetworkMgr& mgr, bool udp, unsigned short tcpPort, unsigned short udpPort) {
            using Access = network::SnapshotBatchTestAccess;

            std::atomic<bool> paused{ false };
            Access::InstallStopTestSender(mgr, udp, paused);

            const auto exercise = [&]() {
                NetworkEvent event{};

                if (!CheckRequest(mgr.StartHost(tcpPort, udpPort), "StartHost") || !WaitEvent(mgr, NetworkEventType::Listening, event, "Listening"))
                    return false;

                tcp_test::TestSocket tcpPeer;
                tcpPeer.value = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (tcpPeer.value == INVALID_SOCKET)
                    return tcp_test::ReportError("socket(TCP)", WSAGetLastError());

                sockaddr_in host{};
                host.sin_family = AF_INET;
                host.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                host.sin_port = htons(tcpPort);

                const auto connected = transport::ConnectTcp(tcpPeer.value, host);
                if (connected.status != transport::IoStatus::Success)
                    return tcp_test::ReportError("connect", connected.errorCode);

                if (!WaitEvent(mgr, NetworkEventType::Connected, event, "Connected"))
                    return false;

                // UDP 시험 첫 조각을 받아줄 로컬 소켓 준비
                tcp_test::TestSocket udpPeer;
                if (udp)
                {
                    udpPeer.value = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                    if (udpPeer.value == INVALID_SOCKET)
                        return tcp_test::ReportError("socket(UDP)", WSAGetLastError());

                    sockaddr_in destination{};
                    destination.sin_family = AF_INET;
                    destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

                    if (bind(udpPeer.value, reinterpret_cast<const sockaddr*>(&destination), sizeof(destination)) == SOCKET_ERROR)
                        return tcp_test::ReportError("bind(UDP)", WSAGetLastError());

                    int addressSize = sizeof(destination);
                    if (getsockname(udpPeer.value, reinterpret_cast<sockaddr*>(&destination), &addressSize) == SOCKET_ERROR)
                        return tcp_test::ReportError("getsockname(UDP)", WSAGetLastError());

                    if (!CheckRequest(mgr.SetUdpPeer(destination), "Set UDP peer") || !CheckQueued(mgr.EnqueueSnapshotBatch(MakeSnapshotBatch(10, 16)), "Queue batch"))
                        return false;
                }
                else if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, MakeQueueHeartbeat(1)), "Queue TCP heartbeat"))
                    return false;

                if (!WaitFor(udp ? "UDP parts remain" : "TCP bytes remain", 5s, [&] {
                    if (mgr.TryPopEvent(event))
                        return UnexpectedEvent(event);

                    return paused.load() ? PollResult::Passed : PollResult::Pending;
                    }))
                {
                    return false;
                }

                // 상대 소켓 유지하고 매니저 쪽에서 종료
                std::cout << "[TEST] Shutdown with pending data" << std::endl;
                const auto started = std::chrono::steady_clock::now();

                mgr.Shutdown();

                const auto elapsed = std::chrono::steady_clock::now() - started;
                std::cout << "[PASS] Shutdown returned in " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms\n";
                return true;
                };

            const bool passed = exercise();
            mgr.Shutdown();
            Access::ClearSendOverrides(mgr);

            if (!passed)
                return false;

            if (!CheckRequest(mgr.StartHost(tcpPort, udpPort), "Restart on same ports"))
                return false;

            NetworkEvent event{};
            const bool restarted = WaitEvent(mgr, NetworkEventType::Listening, event, "Listening again on the same ports");
            mgr.Shutdown();

            return restarted;
        }

        bool RunConcurrentSender(CNetworkMgr& mgr, const sockaddr_in& tcpPeer, std::uint32_t sessionId)
        {
            ConcurrentStatistics statistics{};

            if (!ObserveConcurrentQueues(mgr, statistics, "load-start"))
                return false;

            for (std::uint32_t first = 1; first <= QUEUE_TEST_MESSAGE_COUNT; first += QUEUE_TEST_BATCH_SIZE)
            {
                const std::uint32_t last = first + QUEUE_TEST_BATCH_SIZE - 1;

                for (std::uint32_t sequence = first; sequence <= last; ++sequence)
                {
                    if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, MakeConcurrentHeartbeat(sessionId, sequence)), "Queue Q01 TCP event"))
                        return false;

                    if (!ObserveConcurrentQueues(mgr, statistics))
                        return false;
                }

                if (!WaitForConcurrentAck(mgr, tcpPeer, sessionId, last, true, statistics))
                {
                    return false;
                }
            }

            if (!ObserveConcurrentQueues(mgr, statistics, "load-stopped"))
                return false;

            const auto finalBatch = MakeSnapshotBatch(CONCURRENT_FINAL_TICK, CONCURRENT_PART_COUNT, sessionId);
            const auto finalResult = mgr.EnqueueSnapshotBatch(finalBatch);

            if (finalResult != net::SendResult::Queued &&
                finalResult != net::SendResult::ReplacedPending)
            {
                std::cerr << "[FAIL] Queue final Q01 snapshot"
                    << ", finalTick=" << CONCURRENT_FINAL_TICK
                    << ", sendResult=" << static_cast<int>(finalResult) << '\n';
                return false;
            }

            // TCP 데이터 전부를 확인한 뒤 종료 표식을 보낸다.
            constexpr auto END_SEQUENCE = QUEUE_TEST_MESSAGE_COUNT + 1;

            if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, MakeConcurrentHeartbeat(sessionId, END_SEQUENCE)), "Queue Q01 completion"))
                return false;

            // 종료 표식 이후에는 새 배치를 만들지 않는다.
            if (!WaitForConcurrentAck(mgr, tcpPeer, sessionId, END_SEQUENCE, false, statistics))
                return false;

            if (!ObserveConcurrentQueues(mgr, statistics, "completion-ack-received"))
                return false;

            if (statistics.replacedBatches == 0)
            {
                std::cerr << "[FAIL] No pending batch replacement observed." << " Increase the test load and repeat.\n";

                return false;
            }

            std::cout
                << "[PASS] TCP acknowledged=" << QUEUE_TEST_MESSAGE_COUNT << '\n'
                << "[PASS] Snapshot batches accepted=" << statistics.acceptedBatches << ", replaced=" << statistics.replacedBatches << '\n'
                << "[PASS] Shared queue samples within limits" << ", maxSend=" << statistics.maxSharedSend << ", maxReceive=" << statistics.maxSharedReceive << ", queueFull=" << statistics.queueFull << '\n';

            return true;
        }

        bool RunConcurrentReceiver(CNetworkMgr& mgr, const sockaddr_in& tcpPeer, const sockaddr_in& udpPeer, std::uint32_t sessionId)
        {
            ConcurrentStatistics statistics{};

            if (!ObserveConcurrentQueues(mgr, statistics, "load-start"))
                return false;

            std::uint32_t tcpCount = 0;
            bool completionReceived = false;
            std::size_t finalPartCount = 0;

            constexpr auto END_SEQUENCE = QUEUE_TEST_MESSAGE_COUNT + 1;

            const bool receivedAll = WaitFor("Q01 TCP order and UDP snapshot parts verified", 30s, [&] {
                if (!ObserveConcurrentQueues(mgr, statistics))
                    return PollResult::Failed;

                NetworkEvent event{};

                if (mgr.TryPopEvent(event))
                    return UnexpectedEvent(event);

                ReceivedMessage received{};

                // 한 번의 확인이 무한히 길어지지 않도록 제한한다.
                for (std::size_t drained = 0; drained < 256 && mgr.TryReceive(received); ++drained)
                {
                    const auto& peer = received.transport == TransportType::TCP ? tcpPeer : udpPeer;

                    if (received.sender.sin_family != peer.sin_family ||
                        received.sender.sin_addr.s_addr != peer.sin_addr.s_addr ||
                        received.sender.sin_port != peer.sin_port)
                    {
                        std::cerr << "[FAIL] Q01 sender mismatch\n";
                        return PollResult::Failed;
                    }

                    const auto& message = received.message;

                    if (received.transport == TransportType::TCP)
                    {
                        const auto sequence = message.header.sequence;

                        if (sequence == END_SEQUENCE)
                        {
                            if (completionReceived ||
                                tcpCount != QUEUE_TEST_MESSAGE_COUNT ||
                                message != MakeConcurrentHeartbeat(sessionId, END_SEQUENCE))
                            {
                                std::cerr << "[FAIL] Invalid Q01 completion marker\n";
                                return PollResult::Failed;
                            }

                            completionReceived = true;
                            continue;
                        }

                        if (completionReceived ||
                            tcpCount >= QUEUE_TEST_MESSAGE_COUNT ||
                            message != MakeConcurrentHeartbeat(sessionId, tcpCount + 1))
                        {
                            std::cerr << "[FAIL] Q01 TCP order or fields mismatch" << ", expected=" << tcpCount + 1 << ", actual=" << sequence << '\n';

                            return PollResult::Failed;
                        }

                        ++tcpCount;

                        if (tcpCount % QUEUE_TEST_BATCH_SIZE == 0)
                        {
                            if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, MakeConcurrentHeartbeat(sessionId, tcpCount)), "Queue Q01 TCP ACK"))
                                return PollResult::Failed;
                        }

                        continue;
                    }

                    if (received.transport != TransportType::UDP)
                        return PollResult::Failed;

                    const auto* part =
                        std::get_if<protocol::StateSnapshotPayload>(&message.payload);

                    if (!part ||
                        message.header.type != MessageType::STATE_SNAPSHOT ||
                        message.header.hostTick == 0 ||
                        message.header.hostTick > CONCURRENT_FINAL_TICK ||
                        part->partCount != CONCURRENT_PART_COUNT ||
                        part->partIndex >= CONCURRENT_PART_COUNT)
                    {
                        std::cerr << "[FAIL] Invalid Q01 snapshot part\n";
                        return PollResult::Failed;
                    }

                    const auto expected = MakeSnapshotBatch(message.header.hostTick, CONCURRENT_PART_COUNT, sessionId);

                    if (message != expected.parts[part->partIndex])
                    {
                        std::cerr << "[FAIL] Q01 snapshot fields mixed or corrupted" << ", tick=" << message.header.hostTick << ", part=" << static_cast<int>(part->partIndex) << '\n';

                        return PollResult::Failed;
                    }

                    const bool inserted = statistics.receivedParts.emplace(message.header.hostTick, part->partIndex).second;

                    if (inserted && message.header.hostTick == CONCURRENT_FINAL_TICK)
                        ++finalPartCount;
                }

                return completionReceived && finalPartCount == CONCURRENT_PART_COUNT ? PollResult::Passed : PollResult::Pending;
                });

            if (!receivedAll)
            {
                std::cerr << "[FAIL] Q01 completion incomplete"
                    << ", tcpMarkerReceived=" << completionReceived
                    << ", finalTick=" << CONCURRENT_FINAL_TICK
                    << ", parts=" << finalPartCount << '/'
                    << static_cast<unsigned int>(CONCURRENT_PART_COUNT) << '\n';
                return false;
            }

            std::cout << "[PASS] Final Q01 snapshot received"
                << ", finalTick=" << CONCURRENT_FINAL_TICK
                << ", parts=" << finalPartCount << '/'
                << static_cast<unsigned int>(CONCURRENT_PART_COUNT) << '\n';

            if (!ObserveConcurrentQueues(mgr, statistics, "before-completion-ack"))
                return false;

            if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, MakeConcurrentHeartbeat(sessionId, END_SEQUENCE)), "Queue Q01 completion ACK"))
                return false;

            NetworkEvent event{};

            if (!WaitEvent(mgr, NetworkEventType::Disconnected, event, "Host disconnected after Q01"))
                return false;

            std::cout
                << "[PASS] TCP received in order=" << tcpCount << '\n'
                << "[PASS] Unique snapshot parts verified=" << statistics.receivedParts.size() << '\n'
                << "[PASS] Shared queue samples within limits" << ", maxSend=" << statistics.maxSharedSend << ", maxReceive=" << statistics.maxSharedReceive << '\n';

            return true;
        }

        bool RunRound(CNetworkMgr& mgr, bool host, const std::string& hostIp, unsigned short tcpPort, unsigned short udpPort, std::uint32_t round, TestMode mode)
        {
            const auto started = host
                ? mgr.StartHost(tcpPort, udpPort)
                : mgr.StartClient(hostIp, tcpPort, udpPort);

            if (!CheckRequest(started, "Start"))
                return false;

            NetworkEvent event{};

            if (host && !WaitEvent(mgr, NetworkEventType::Listening, event, "Listening"))
                return false;

            if (!WaitEvent(mgr, NetworkEventType::Connected, event, "Connected", 60s))
                return false;

            const sockaddr_in tcpPeer = event.peer;
            const std::uint32_t sessionId = 1000 + round;
            const std::uint32_t sequence = round * 10;
            const protocol::UdpToken token = 0x0102030405060708ULL + round;

            const auto ready = MakeMessage(MessageType::HEARTBEAT, protocol::HeartbeatPayload{}, 32, sessionId, 100);
            const auto done = MakeMessage(MessageType::HEARTBEAT, protocol::HeartbeatPayload{}, 32, sessionId, 103);

            protocol::AcceptPayload acceptPayload{};
            acceptPayload.udpToken = token;

            protocol::UdpRegisterPayload registerPayload{};
            registerPayload.udpToken = token;

            const auto join = MakeMessage(MessageType::JOIN, protocol::JoinPayload{}, 32, 0, sequence + 1);
            const auto accept = MakeMessage(MessageType::ACCEPT, acceptPayload, 44, sessionId, sequence + 2);
            const auto udpRegister = MakeMessage(MessageType::UDP_REGISTER, registerPayload, 44, sessionId, sequence + 3);
            const auto udpAck = MakeMessage(MessageType::UDP_ACK, protocol::UdpAckPayload{}, 36, sessionId, sequence + 4);

            ReceivedMessage received{};

            if (host)
            {
                if (mgr.EnqueueSend(net::Channel::Udp, udpAck) != net::SendResult::InvalidRequest)
                {
                    std::cerr << "[FAIL] Expected UDP peer to be unset before registration\n";
                    return false;
                }
                std::cout << "[PASS] UDP peer unset before registration\n";

                if (!Receive(mgr, TransportType::TCP, join, tcpPeer, true, "TCP JOIN", received))
                    return false;

                if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, accept), "Queue ACCEPT"))
                    return false;

                // Client의 UDP 포트는 운영체제가 배정하므로 수신한 주소를 사용한다.
                if (!Receive(mgr, TransportType::UDP, udpRegister,
                    tcpPeer, false, "UDP_REGISTER", received))
                {
                    return false;
                }

                if (!CheckRequest(mgr.SetUdpPeer(received.sender), "Set verified UDP peer"))
                    return false;

                const sockaddr_in clientUdpPeer = received.sender;

                if (!CheckQueued(mgr.EnqueueSend(net::Channel::Udp, udpAck), "Queue UDP_ACK"))
                    return false;

                if (mode == TestMode::Concurrent)
                {
                    return Receive(mgr, TransportType::TCP, ready, tcpPeer, true, "Q01 Client ready", received) && RunConcurrentSender(mgr, tcpPeer, sessionId);
                }

                if (mode == TestMode::GameFlow)
                {
                    const auto expectedInput = game_flow_test::MakeClientInput(sessionId);

                    if (!Receive(mgr, TransportType::UDP, expectedInput, clientUdpPeer, true,
                        "Host verified PLAYER_INPUT", received))
                    {
                        return false;
                    }

                    auto world = game_flow_test::MakeInitialWorld();

                    // Host 입력은 네트워크를 거치지 않고 로컬에서 사용
                    protocol::PlayerInputPayload hostInput{};
                    hostInput.playerId = 0;
                    hostInput.moveBits = protocol::MoveBit::RIGHT;

                    // 수신 비교를 통과했으므로 PLAYER_INPUT 본문임이 확인됨
                    const auto& clientInput =
                        std::get<protocol::PlayerInputPayload>(received.message.payload);

                    // 시험용 고정 틱 경계에서 양쪽 입력 적용
                    game_flow_test::ApplyInput(world[0], hostInput);
                    game_flow_test::ApplyInput(world[1], clientInput);

                    const auto batch = game_flow_test::MakeSnapshot(sessionId, world);
                    const auto expected = game_flow_test::MakeExpectedSnapshot(sessionId);

                    if (batch != expected)
                    {
                        std::cerr << "[FAIL] Host simulation differs from expected state\n";
                        return false;
                    }

                    std::cout << "[PASS] Host tick=121, P0.x=" << world[0].pos.x
                        << ", P1.x=" << world[1].pos.x << '\n';

                    if (!CheckQueued(mgr.EnqueueSnapshotBatch(batch), "Queue calculated snapshot"))
                        return false;

                    // Client의 검증 완료 응답을 받은 뒤 종료
                    return Receive(mgr, TransportType::TCP, done, tcpPeer, true,
                        "Client verified calculated state", received);
                }

                if (mode == TestMode::SnapshotBatch)
                {
                    std::cout << "[HOST] UDP_ACK queued\n";
                    // 다음 단계에서 TCP·UDP 시험 메시지 송신을 연결한다.

                    return Receive(mgr, TransportType::TCP, ready, tcpPeer, true, "Client ready", received)
                        && SendSnapshotBatchFixture(mgr, sessionId)
                        && Receive(mgr, TransportType::TCP, done, tcpPeer, true, "Client verified batch", received);
                }

                // Client는 UDP_ACK를 검증한 뒤 연결을 닫는다.
                return WaitEvent(mgr, NetworkEventType::Disconnected, event, "Disconnected");
            }

            if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, join), "Queue JOIN"))
                return false;

            if (!Receive(mgr, TransportType::TCP, accept, tcpPeer, true, "TCP ACCEPT", received))
                return false;

            sockaddr_in udpPeer = tcpPeer;
            udpPeer.sin_port = htons(udpPort);

            if (!CheckQueued(mgr.EnqueueSend(net::Channel::Udp, udpRegister), "Queue UDP_REGISTER"))
                return false;

            if (!Receive(mgr, TransportType::UDP, udpAck, udpPeer, true, "UDP_ACK", received))
                return false;

            if (mode == TestMode::Concurrent)
            {
                return CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, ready), "Queue Q01 ready") && RunConcurrentReceiver(mgr, tcpPeer, udpPeer, sessionId);
            }

            if (mode == TestMode::GameFlow)
            {
                const auto input = game_flow_test::MakeClientInput(sessionId);

                if (!CheckQueued(mgr.EnqueueSend(net::Channel::Udp, input), "Queue PLAYER_INPUT"))
                    return false;

                const auto expected = game_flow_test::MakeExpectedSnapshot(sessionId);

                if (!Receive(mgr, TransportType::UDP, expected.parts.front(), udpPeer, true,
                    "Client verified snapshot fields and tick", received))
                {
                    return false;
                }

                const auto& snapshot =
                    std::get<protocol::StateSnapshotPayload>(received.message.payload);

                // Client의 메인 스레드에서 수신 상태를 시험용 표시 데이터로 반영
                game_flow_test::World displayed{};
                for (std::size_t index = 0; index < displayed.size(); ++index)
                    displayed[index] = snapshot.objects[index];

                std::cout << "[PASS] Client applied tick=" << snapshot.snapshotTick
                    << ", P0.x=" << displayed[0].pos.x
                    << ", P1.x=" << displayed[1].pos.x << '\n';

                return CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, done), "Queue verification result")
                    && WaitEvent(mgr, NetworkEventType::Disconnected, event, "Host disconnected");
            }

            if (mode == TestMode::SnapshotBatch)
            {
                std::cout << "[CLIENT] UDP_ACK verified\n";

                // 다음 단계에서 TCP·UDP 시험 메시지 수신을 연결한다.
                return CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, ready), "Queue ready")
                    && ReceiveSnapshotBatchFixture(mgr, tcpPeer, udpPeer, sessionId)
                    && CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, done), "Queue completion")
                    && WaitEvent(mgr, NetworkEventType::Disconnected, event, "Host disconnected");
            }

            return true;
        }
    }

    bool RunReceiveOverflow(unsigned short tcpPort, unsigned short udpPort)
    {
        auto& mgr = *CNetworkMgr::GetInst();
        if (!CheckRequest(mgr.StartHost(tcpPort, udpPort), "StartHost"))
            return false;

        const auto test = [&]()
            {
                NetworkEvent event{};
                if (!WaitEvent(mgr, NetworkEventType::Listening, event, "Listening"))
                    return false;

                tcp_test::TestSocket peer;
                peer.value = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (peer.value == INVALID_SOCKET)
                    return tcp_test::ReportError("socket", WSAGetLastError());

                sockaddr_in address{};
                address.sin_family = AF_INET;
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                address.sin_port = htons(tcpPort);

                const auto connected = transport::ConnectTcp(peer.value, address);
                if (connected.status != transport::IoStatus::Success)
                    return tcp_test::ReportError("connect", connected.errorCode);

                // Connected가 한 칸을 차지한다. 마지막 메시지가 상한을 넘긴다.
                constexpr auto limit = net::MAX_RECV_QUEUE_ENTRIES;
                const auto heartbeat = [](std::uint32_t sequence)
                    {
                        return MakeMessage(MessageType::HEARTBEAT, protocol::HeartbeatPayload{},
                            static_cast<std::uint32_t>(protocol::HEADER_BYTES), 1, sequence);
                    };

                std::vector<char> bytes;
                std::vector<std::uint8_t> frame;
                for (std::uint32_t sequence = 1; sequence <= limit; ++sequence)
                {
                    const auto error = protocol::CPacketCodec::Encode(heartbeat(sequence), frame);
                    if (error != protocol::CodecError::NONE)
                    {
                        std::cerr << "[FAIL] Encode HEARTBEAT, codecError=" << static_cast<int>(error) << '\n';
                        return false;
                    }

                    const auto* begin = reinterpret_cast<const char*>(frame.data());
                    bytes.insert(bytes.end(), begin, begin + frame.size());
                }

                if (!tcp_test::TransferExact(peer.value, bytes.data(), bytes.size(), true))
                    return false;

                // 매니저가 소켓을 닫을 때까지 수신 큐에서 꺼내지 않는다.
                if (!WaitFor("Peer closed after overflow", 5s, [&]
                    {
                        char byte{};
                        const auto result = transport::ReceiveTcp(peer.value, &byte, 1);
                        if (result.status == transport::IoStatus::WouldBlock)
                            return PollResult::Pending;

                        if (result.status == transport::IoStatus::Closed ||
                            (result.status == transport::IoStatus::Error && result.errorCode == WSAECONNRESET))
                        {
                            return PollResult::Passed;
                        }

                        return PollResult::Failed;
                    }))
                {
                    return false;
                }

                if (!WaitEvent(mgr, NetworkEventType::Connected, event, "Connected event preserved"))
                    return false;

                ReceivedMessage received{};
                for (std::uint32_t sequence = 1; sequence < limit; ++sequence)
                {
                    if (!mgr.TryReceive(received) || received.transport != TransportType::TCP ||
                        received.message != heartbeat(sequence))
                    {
                        std::cerr << "[FAIL] Missing or incorrect HEARTBEAT at sequence " << sequence << '\n';
                        return false;
                    }
                }

                if (mgr.TryReceive(received))
                {
                    std::cerr << "[FAIL] Accepted more messages than the combined queue limit allows\n";
                    return false;
                }

                std::cout << "[PASS] " << limit - 1 << " messages preserved in order\n";

                if (!mgr.TryPopEvent(event) || event.type != NetworkEventType::Error ||
                    event.socketError != WSAENOBUFS || mgr.TryPopEvent(event))
                {
                    std::cerr << "[FAIL] Expected exactly one WSAENOBUFS event\n";
                    return false;
                }

                std::cout << "[PASS] WSAENOBUFS reported once\n";
                return true;
            };

        const bool passed = test();
        mgr.Shutdown();

        if (passed)
            std::cout << "[SUITE] PASS\n";

        return passed;
    }

    bool RunSnapshotBatchTest()
    {
        using Access = network::SnapshotBatchTestAccess;

        const auto batchA = MakeSnapshotBatch(10);
        const auto batchB = MakeSnapshotBatch(11);
        const auto batchC = MakeSnapshotBatch(12);

        const auto pendingMatches = [](CNetworkMgr& mgr, const net::SnapshotBatch& expected)
            {
                const auto pending = Access::PeekPending(mgr);
                return pending && *pending == expected;
            };

        const bool b01 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                return mgr.EnqueueSnapshotBatch(batchA) == net::SendResult::Queued
                    && pendingMatches(mgr, batchA);
            });

        const bool b02 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                return mgr.EnqueueSnapshotBatch(batchA) == net::SendResult::Queued
                    && mgr.EnqueueSnapshotBatch(batchB) == net::SendResult::ReplacedPending
                    && pendingMatches(mgr, batchB);
            });

        const bool b03 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                if (mgr.EnqueueSnapshotBatch(batchA) != net::SendResult::Queued)
                    return false;

                const auto inFlight = Access::TakePending(mgr);
                if (!inFlight || *inFlight != batchA || Access::PeekPending(mgr))
                    return false;

                return mgr.EnqueueSnapshotBatch(batchB) == net::SendResult::Queued
                    && mgr.EnqueueSnapshotBatch(batchC) == net::SendResult::ReplacedPending
                    && *inFlight == batchA
                    && pendingMatches(mgr, batchC);
            });

        const auto rejectPreservingPending = [&](const net::SnapshotBatch& rejected,
            net::SendResult expectedResult)
            {
                return Access::WithConnectedHost([&](CNetworkMgr& mgr)
                    {
                        return mgr.EnqueueSnapshotBatch(batchA) == net::SendResult::Queued
                            && mgr.EnqueueSnapshotBatch(rejected) == expectedResult
                            && pendingMatches(mgr, batchA)
                            && mgr.EnqueueSnapshotBatch(batchB) == net::SendResult::ReplacedPending
                            && pendingMatches(mgr, batchB);
                    });
            };

        const auto candidate = MakeSnapshotBatch(20);

        auto mismatchedSession = candidate;
        ++mismatchedSession.parts[1].header.sessionId;
        const bool b04 = rejectPreservingPending(mismatchedSession, net::SendResult::InvalidRequest);

        auto duplicatePartIndex = candidate;
        std::get<protocol::StateSnapshotPayload>(duplicatePartIndex.parts[1].payload).partIndex = 0;
        const bool duplicateIndexRejected = rejectPreservingPending(
            duplicatePartIndex, net::SendResult::InvalidRequest);

        auto mismatchedPartCount = candidate;
        std::get<protocol::StateSnapshotPayload>(mismatchedPartCount.parts[1].payload).partCount = 3;
        const bool partCountRejected = rejectPreservingPending(
            mismatchedPartCount, net::SendResult::InvalidRequest);
        const bool b05 = duplicateIndexRejected && partCountRejected;

        auto oversizedPart = candidate;
        auto& objects = std::get<protocol::StateSnapshotPayload>(oversizedPart.parts[0].payload).objects;
        objects.resize(protocol::MAX_SNAPSHOT_OBJECTS_PER_PACKET + 1);
        for (std::size_t i = 0; i < objects.size(); ++i)
            objects[i].objectId = static_cast<protocol::ObjectId>(i + 100);

        const bool oversizedPartRejected = rejectPreservingPending(oversizedPart, net::SendResult::TooLarge);

        auto tooManyParts = candidate;
        tooManyParts.parts.resize(net::MAX_SNAPSHOT_PARTS_PER_BATCH + 1);
        const bool partLimitRejected = rejectPreservingPending(tooManyParts, net::SendResult::TooLarge);
        const bool b06 = oversizedPartRejected && partLimitRejected;

        const bool b07 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                if (mgr.EnqueueSnapshotBatch(batchA) != net::SendResult::Queued)
                    return false;

                const auto inFlight = Access::TakePending(mgr);
                if (!inFlight || *inFlight != batchA)
                    return false;

                return mgr.EnqueueSnapshotBatch(batchB) == net::SendResult::Queued
                    && mgr.EnqueueSnapshotBatch(batchB) == net::SendResult::StaleBatch
                    && pendingMatches(mgr, batchB)
                    && mgr.EnqueueSnapshotBatch(batchA) == net::SendResult::StaleBatch
                    && pendingMatches(mgr, batchB)
                    && *inFlight == batchA;
            });

        const bool b08 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                const auto first = MakeQueueHeartbeat(1);
                const auto second = MakeQueueHeartbeat(2);

                if (mgr.EnqueueSend(net::Channel::Tcp, first) != net::SendResult::Queued
                    || mgr.EnqueueSnapshotBatch(batchA) != net::SendResult::Queued
                    || mgr.EnqueueSnapshotBatch(batchB) != net::SendResult::ReplacedPending
                    || mgr.EnqueueSend(net::Channel::Tcp, second) != net::SendResult::Queued
                    || mgr.EnqueueSnapshotBatch(batchC) != net::SendResult::ReplacedPending)
                {
                    return false;
                }

                const auto requests = Access::PeekSendRequests(mgr);
                return requests.size() == 2
                    && requests[0].transport == TransportType::TCP && requests[0].message == first
                    && requests[1].transport == TransportType::TCP && requests[1].message == second
                    && pendingMatches(mgr, batchC);
            });

        const bool b09 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                if (mgr.EnqueueSnapshotBatch(batchA) != net::SendResult::Queued)
                    return false;

                const auto singleSlots = net::MAX_SEND_QUEUE_ENTRIES - batchA.parts.size();
                for (std::size_t i = 0; i < singleSlots; ++i)
                {
                    if (mgr.EnqueueSend(net::Channel::Tcp, MakeQueueHeartbeat(static_cast<std::uint32_t>(i + 1)))
                        != net::SendResult::Queued)
                    {
                        return false;
                    }
                }

                return mgr.EnqueueSend(net::Channel::Tcp, MakeQueueHeartbeat(static_cast<std::uint32_t>(singleSlots + 1)))
                    == net::SendResult::QueueFull
                    && mgr.EnqueueSnapshotBatch(MakeSnapshotBatch(20, 3)) == net::SendResult::QueueFull
                    && pendingMatches(mgr, batchA)
                    && mgr.EnqueueSnapshotBatch(batchB) == net::SendResult::ReplacedPending
                    && pendingMatches(mgr, batchB)
                    && Access::PeekSendRequests(mgr).size() == singleSlots;
            });

        const bool b10 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                auto original = batchA;
                if (mgr.EnqueueSnapshotBatch(original) != net::SendResult::Queued)
                    return false;

                auto& payload = std::get<protocol::StateSnapshotPayload>(original.parts[0].payload);
                ++payload.objects[0].pos.x;

                return pendingMatches(mgr, batchA);
            });

        const bool b11 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                if (mgr.EnqueueSnapshotBatch(batchA) != net::SendResult::Queued)
                    return false;

                mgr.Shutdown();

                protocol::PlayerInputPayload payload{};
                payload.inputSequence = 1;
                const auto input = MakeMessage(MessageType::PLAYER_INPUT, payload, 40,
                    batchA.parts.front().header.sessionId, 1);

                return mgr.EnqueueSnapshotBatch(batchB) == net::SendResult::NotRunning
                    && mgr.EnqueueSend(net::Channel::Udp, input) == net::SendResult::NotRunning
                    && !Access::PeekPending(mgr)
                    && Access::PeekSendRequests(mgr).empty();
            });

        const bool b12 = Access::WithConnectedHost([&](CNetworkMgr& mgr)
            {
                if (mgr.EnqueueSnapshotBatch(batchC) != net::SendResult::Queued
                    || mgr.EnqueueSend(net::Channel::Tcp, MakeQueueHeartbeat(1)) != net::SendResult::Queued)
                {
                    return false;
                }

                Access::RecordReceiveOverflow(mgr);
                mgr.Shutdown();

                if (!Access::PrepareConnectedHost(mgr))
                    return false;

                NetworkEvent event{};
                // 같은 ID에 더 낮은 틱을 등록해 이전 수락 기록의 제거를 확인한다.
                return !mgr.TryPopEvent(event)
                    && Access::PeekSendRequests(mgr).empty()
                    && mgr.EnqueueSnapshotBatch(batchA) == net::SendResult::Queued
                    && pendingMatches(mgr, batchA);
            });

        std::cout << (b01 ? "[PASS]" : "[FAIL]") << " B01 Initial batch queued\n";
        std::cout << (b02 ? "[PASS]" : "[FAIL]") << " B02 Pending batch replaced\n";
        std::cout << (b03 ? "[PASS]" : "[FAIL]") << " B03 In-flight batch preserved\n";

        std::cout << (b04 ? "[PASS]" : "[FAIL]") << " B04 Mismatched session rejected\n";
        std::cout << (b05 ? "[PASS]" : "[FAIL]") << " B05 Invalid part index or count rejected\n";
        std::cout << (b06 ? "[PASS]" : "[FAIL]") << " B06 Batch size limits enforced\n";
        std::cout << (b07 ? "[PASS]" : "[FAIL]") << " B07 Same and older ticks rejected\n";

        std::cout << (b08 ? "[PASS]" : "[FAIL]") << " B08 TCP requests preserved during batch replacement\n";
        std::cout << (b09 ? "[PASS]" : "[FAIL]") << " B09 Combined send queue limit enforced\n";
        std::cout << (b10 ? "[PASS]" : "[FAIL]") << " B10 Queued batch owns its data\n";

        std::cout << (b11 ? "[PASS]" : "[FAIL]") << " B11 Batch and input rejected after shutdown\n";
        std::cout << (b12 ? "[PASS]" : "[FAIL]") << " B12 Restart clears pending data, ticks and overflow\n";

        const bool retryPassed = Access::WithConnectedHost([&](CNetworkMgr& mgr) {
            return Access::CheckWouldBlockRetry(mgr, batchA);
            });
        std::cout << (retryPassed ? "[PASS]" : "[FAIL]") << " UDP WouldBlock retries the same snapshot part\n";

        const bool passed = b01 && b02 && b03 && b04 && b05 && b06 && b07 && b08 && b09 && b10 && b11 && b12 && retryPassed;
        std::cout << (passed ? "[SUITE] PASS\n" : "[SUITE] FAIL\n");

        return passed;
    }

    bool RunQueueTest(bool host, const std::string& hostIp, unsigned short tcpPort, unsigned short udpPort)
    {
        auto& mgr = *CNetworkMgr::GetInst();

        const auto started = host
            ? mgr.StartHost(tcpPort, udpPort)
            : mgr.StartClient(hostIp, tcpPort, udpPort);

        if (!CheckRequest(started, "Start queue test"))
            return false;

        NetworkEvent event{};
        bool passed = true;

        if (host)
            passed = WaitEvent(mgr, NetworkEventType::Listening, event, "Listening");

        if (passed)
            passed = WaitEvent(mgr, NetworkEventType::Connected, event, "Connected", 60s);

        if (passed)
        {
            const sockaddr_in peer = event.peer;
            passed = host ? RunQueueReceiver(mgr, peer) : RunQueueSender(mgr, peer);
        }

        mgr.Shutdown();

        if (passed)
            std::cout << "[SUITE] PASS\n";

        return passed;
    }

    bool RunSessionApproval(bool host, const std::string& hostIp, unsigned short tcpPort, unsigned short udpPort, SessionJoinTest joinTest, SessionHeartbeatTest heartbeatTest)
    {
        using network::SessionState;
        using namespace std::chrono_literals;

        constexpr std::uint32_t TEST_START_TICK = 120;

        network::CSessionMgr session(*CNetworkMgr::GetInst());

        if (!host && joinTest == SessionJoinTest::InvalidIp)
        {
            const auto result = session.StartClient("256.0.0.1", tcpPort, udpPort);

            if (result != network::NetworkResult::InvalidArgument || session.GetState() != SessionState::Idle)
            {
                std::cerr << "[FAIL] Expected InvalidArgument and Idle after invalid IPv4\n";
                session.Stop();
                std::cout << "[SUITE] FAIL\n";
                return false;
            }

            std::cout << "[PASS] Invalid IPv4 rejected and session remained Idle\n";
            std::cout << "[TEST] Retrying with " << hostIp << '\n';
        }

        if (!host && joinTest == SessionJoinTest::ConnectionRefused)
        {
            if (!CheckSessionConnectionRefused(session, udpPort))
            {
                std::cout << "[SUITE] FAIL\n";
                return false;
            }

            std::cout << "[TEST] Retrying with " << hostIp << '\n';
        }

        const auto started = host
            ? session.StartHost(tcpPort, udpPort)
            : session.StartClient(hostIp, tcpPort, udpPort);

        if (!CheckRequest(started, "Start session"))
            return false;

        const auto pollReady = [&session]() -> PollResult
            {
                session.Update();

                const auto state = session.GetState();
                if (state == SessionState::Failed || state == SessionState::Disconnected)
                    return PollResult::Failed;

                return session.IsClientReady() ? PollResult::Passed : PollResult::Pending;
            };

        const auto pollClientLoaded = [&session]() -> PollResult
            {
                session.Update();

                if (session.GetState() != SessionState::Loading)
                    return PollResult::Failed;

                return session.HasClientLoaded() ? PollResult::Passed : PollResult::Pending;
            };

        const auto check = [](bool condition, const char* step)
            {
                std::cout << (condition ? "[PASS] " : "[FAIL] ") << step << '\n';
                return condition;
            };


        bool passed = false;

        if (host)
        {
            std::cout << "Waiting for session-client...\n";
            passed = WaitForSessionState(session, SessionState::UdpRegistered, "Host registered UDP peer", 60s);

            if (passed)
                passed = check(session.RequestLoad() == net::SendResult::InvalidRequest, "LOAD rejected before READY");

            if (passed)
                passed = WaitFor("Host processed READY", 5s, pollReady);

            if (passed)
                passed = CheckQueued(session.RequestLoad(), "Queue LOAD");

            if (passed)
                passed = WaitFor("Host processed LOADED", 5s, pollClientLoaded);

            if (passed)
                passed = check(session.RequestStart(TEST_START_TICK) == net::SendResult::InvalidRequest, "START rejected before Host finished loading");

            if (passed)
                passed = check(session.NotifyLocalLoaded(), "Host loading completed");

            if (passed)
                passed = CheckQueued(session.RequestStart(TEST_START_TICK), "Queue START");

            if (passed)
                passed = check(session.GetState() == SessionState::Started, "Host entered Started");

            if (passed && heartbeatTest == SessionHeartbeatTest::None)
                passed = WaitForSessionState(session, SessionState::Disconnected, "Client disconnected after start test", 5s);
        }
        else
        {
            passed = WaitForSessionState(session, SessionState::UdpRegistered, "Client received and verified UDP_ACK", 5s);

            if (passed)
                passed = CheckQueued(session.RequestReady(true), "Queue READY");

            if (passed)
                passed = WaitForSessionState(session, SessionState::Loading, "Client applied ROOM_STATE and LOAD", 5s);

            if (passed)
                passed = WaitForSessionState(session, SessionState::Loading, "Client received LOAD", 5s);

            if (passed)
                passed = check(session.NotifyLocalLoaded(), "Client loading completed and LOADED queued");

            if (passed)
                passed = WaitForSessionState(session, SessionState::Started, "Client received START", 5s);

            if (passed)
                passed = check(session.GetStartInfo().startHostTick == TEST_START_TICK, "Client verified startHostTick");
        }

        if (passed && heartbeatTest != SessionHeartbeatTest::None)
            passed = RunHeartbeatPhase(session, heartbeatTest);

        session.Stop();
        std::cout << (passed ? "[SUITE] PASS\n" : "[SUITE] FAIL\n");

        return passed;
    }

    bool RunSessionRoomLifecycle(unsigned short tcpPort, unsigned short udpPort)
    {
        using network::SessionState;

        network::CSessionMgr session(*CNetworkMgr::GetInst());

        for (int round = 1; round <= 2; ++round)
        {
            std::cout << "=== Session room test " << round << " ===\n";

            if (!CheckRequest(session.StartHost(tcpPort, udpPort), "StartHost"))
            {
                std::cout << "[SUITE] FAIL\n";
                return false;
            }

            const char* step = round == 1 ? "Room is listening" : "Room recreated on the same ports";
            const bool listening = WaitForSessionState(session, SessionState::Listening, step, std::chrono::seconds(5));

            // Listening 대기가 실패해도 시작된 세션은 정리
            session.Stop();

            if (!listening)
            {
                std::cout << "[SUITE] FAIL\n";
                return false;
            }

            if (session.GetState() != SessionState::Idle)
            {
                std::cout << "[FAIL] Session did not return to Idle\n";
                std::cout << "[SUITE] FAIL\n";
                return false;
            }

            std::cout << "[PASS] Room closed and session returned to Idle\n";

            if (round == 1)
            {
                session.Stop();

                if (session.GetState() != SessionState::Idle)
                {
                    std::cout << "[FAIL] Repeated Stop changed session state\n";
                    std::cout << "[SUITE] FAIL\n";
                    return false;
                }

                std::cout << "[PASS] Repeated Stop preserved Idle\n";
            }
        }

        std::cout << "[SUITE] PASS\n";
        return true;
    }

    bool RunSessionReset(unsigned short tcpPort, unsigned short udpPort)
    {
        using network::CSessionMgr;
        using network::SessionState;
        using Access = network::SnapshotBatchTestAccess;

        const bool passed = Access::WithLocalPeers([&](CNetworkMgr& hostNetwork, CNetworkMgr& clientNetwork) {
            CSessionMgr host(hostNetwork);
            CSessionMgr client(clientNetwork);

            const auto check = [](bool condition, const char* step) {
                auto& out = condition ? std::cout : std::cerr;
                out << (condition ? "[PASS] " : "[FAIL] ") << step << '\n';
                return condition;
                };

            const auto startRound = [&](const char* step) {
                if (!CheckRequest(host.StartHost(tcpPort, udpPort), "Start host") ||
                    !WaitForSessionState(host, SessionState::Listening, "Host listening", 5s) ||
                    !CheckRequest(client.StartClient("127.0.0.1", tcpPort, udpPort), "Start client"))
                    return false;

                bool hostReadyRequested = false;
                bool clientReadyRequested = false;
                const auto failed = [](SessionState state) {
                    return state == SessionState::Failed || state == SessionState::Disconnected || state == SessionState::Rejected;
                    };

                return WaitFor(step, 10s, [&] {

                    host.Update();
                    client.Update();

                    if (failed(host.GetState()) || failed(client.GetState()) || !session_data_test::AdvanceSession(host, hostReadyRequested) || !session_data_test::AdvanceSession(client, clientReadyRequested))
                        return PollResult::Failed;

                    return (host.GetState() == SessionState::Started && client.GetState() == SessionState::Started) ? PollResult::Passed : PollResult::Pending;
                    });
                };

            const auto waitForReceived = [&](MessageType type, std::uint32_t sessionId, std::size_t count, const char* step) {
                return WaitFor(step, 3s, [&] {
                    return Access::CountReceived(clientNetwork, type, sessionId) >= count ? PollResult::Passed : PollResult::Pending;
                    });
                };

            if (!startRound("Session A started on both peers"))
                return false;

            const auto sessionA = host.GetSessionId();
            if (!check(sessionA != 0 && client.GetSessionId() == sessionA, "Session A IDs match"))
                return false;

            protocol::SpawnPayload spawn{};
            spawn.eventId = 1;
            spawn.objectId = 101;
            auto pendingSpawn = spawn;
            pendingSpawn.eventId = 2;
            pendingSpawn.objectId = 102;
            const auto startTickA = host.GetStartInfo().startHostTick;
            if (!CheckQueued(host.SendSpawn(spawn, startTickA), "Queue first Session A SPAWN") ||
                !CheckQueued(host.SendSpawn(pendingSpawn, startTickA), "Queue pending Session A SPAWN") ||
                !waitForReceived(MessageType::SPAWN, sessionA, 2, "Both Session A events reached the client"))
                return false;

            client.Update();
            protocol::SpawnPayload receivedSpawn{};
            protocol::PacketHeader header{};
            if (!check(client.TryReceiveSpawn(receivedSpawn, header) && receivedSpawn == spawn && header.sessionId == sessionA && Access::CountReceived(clientNetwork, MessageType::SPAWN, sessionA) == 0, "Session A consumed the first event and left the second in its game queue"))
                return false;

            client.Stop();
            if (!WaitForSessionState(host, SessionState::Disconnected, "Host detected Session A disconnect", 5s))
                return false;
            host.Stop();

            if (!check(host.GetState() == SessionState::Idle && client.GetState() == SessionState::Idle &&
                host.GetSessionId() == 0 && client.GetSessionId() == 0, "Stop reset both peers to Idle") ||
                !startRound("Session B started on the same ports"))
                return false;

            const auto sessionB = host.GetSessionId();
            ReceivedMessage unexpected{};
            if (!check(sessionB != 0 && sessionB != sessionA && client.GetSessionId() == sessionB,
                "Session B has a new matching session ID") ||
                !check(!client.TryReceiveGame(unexpected), "Session B game queue has no pending Session A event"))
                return false;

            const auto snapshotTick = host.GetStartInfo().startHostTick + 3;
            const auto currentBatch = MakeSnapshotBatch(snapshotTick, 1, sessionB);
            auto staleBatch = currentBatch;
            staleBatch.parts.front().header.sessionId = sessionA;

            if (!CheckQueued(hostNetwork.EnqueueSnapshotBatch(staleBatch), "Send old-session snapshot over Session B UDP socket") ||
                !waitForReceived(MessageType::STATE_SNAPSHOT, sessionA, 1, "Old-session snapshot reached the client transport"))
                return false;

            client.Update();
            if (!check(client.GetState() == SessionState::Started && !client.TryReceiveGame(unexpected),
                "Client rejected the old session ID") ||
                !CheckQueued(host.EnqueueSnapshotBatch(currentBatch), "Queue current-session snapshot") ||
                !waitForReceived(MessageType::STATE_SNAPSHOT, sessionB, 1, "Current-session snapshot reached the client transport"))
                return false;

            client.Update();
            protocol::StateSnapshotPayload snapshot{};
            const auto& expectedSnapshot = std::get<protocol::StateSnapshotPayload>(currentBatch.parts.front().payload);
            if (!check(client.TryReceiveSnapshot(snapshot, header) && header.sessionId == sessionB && snapshot == expectedSnapshot,
                "Client accepted the current session snapshot"))
                return false;

            spawn.objectId = 201;
            if (!CheckQueued(host.SendSpawn(spawn, snapshotTick), "Reuse Session A event ID in Session B") ||
                !waitForReceived(MessageType::SPAWN, sessionB, 1, "Reused event ID reached the client transport"))
                return false;

            client.Update();
            return check(client.TryReceiveSpawn(receivedSpawn, header) && header.sessionId == sessionB &&
                receivedSpawn == spawn && !client.TryReceiveGame(unexpected), "Client accepted the reused event ID once in Session B");
            });

        std::cout << (passed ? "[SUITE] PASS\n" : "[SUITE] FAIL\n");
        return passed;
    }

    bool RunSessionBadTokenClient(const std::string& hostIp, unsigned short tcpPort, unsigned short udpPort)
    {
        auto& mgr = *CNetworkMgr::GetInst();

        if (!CheckRequest(mgr.StartClient(hostIp, tcpPort, udpPort), "Start bad-token client"))
            return false;

        const auto runTest = [&]() -> bool
            {
                NetworkEvent connected{};
                if (!WaitEvent(mgr, NetworkEventType::Connected, connected, "Connected"))
                    return false;

                const protocol::Message join{};
                if (!CheckQueued(mgr.EnqueueSend(net::Channel::Tcp, join), "Queue JOIN"))
                    return false;

                std::uint32_t sessionId = 0;
                protocol::PlayerSlot playerId = protocol::INVALID_PLAYER_SLOT;
                protocol::UdpToken validToken = 0;

                const auto pollAccept = [&]() -> PollResult
                    {
                        NetworkEvent event{};
                        if (mgr.TryPopEvent(event))
                            return UnexpectedEvent(event);

                        ReceivedMessage received{};
                        if (!mgr.TryReceive(received))
                            return PollResult::Pending;

                        const auto& message = received.message;
                        const auto* accept = std::get_if<protocol::AcceptPayload>(&message.payload);

                        if (received.transport != TransportType::TCP ||
                            message.header.type != MessageType::ACCEPT ||
                            message.header.sessionId == 0 ||
                            !accept || accept->assignedPlayerId != 1 || accept->udpToken == 0)
                        {
                            return PollResult::Failed;
                        }

                        sessionId = message.header.sessionId;
                        playerId = accept->assignedPlayerId;
                        validToken = accept->udpToken;
                        return PollResult::Passed;
                    };

                if (!WaitFor("Receive TCP ACCEPT", std::chrono::seconds(5), pollAccept))
                    return false;

                protocol::UdpRegisterPayload payload{};
                payload.playerId = playerId;
                payload.udpToken = validToken == 1 ? 2 : 1;

                auto request = MakeMessage(MessageType::UDP_REGISTER, payload, 44, sessionId, 1);

                if (!CheckQueued(mgr.EnqueueSend(net::Channel::Udp, request), "Queue wrong-token UDP_REGISTER"))
                    return false;

                if (!ExpectNoUdpAck(mgr))
                    return false;

                payload.udpToken = validToken;
                request.payload = payload;
                request.header.sequence = 2;

                if (!CheckQueued(mgr.EnqueueSend(net::Channel::Udp, request), "Queue valid UDP_REGISTER"))
                    return false;

                const auto pollAck = [&]() -> PollResult
                    {
                        NetworkEvent event{};
                        if (mgr.TryPopEvent(event))
                            return UnexpectedEvent(event);

                        ReceivedMessage received{};
                        if (!mgr.TryReceive(received))
                            return PollResult::Pending;

                        const auto& message = received.message;
                        const auto* ack = std::get_if<protocol::UdpAckPayload>(&message.payload);

                        if (received.transport != TransportType::UDP ||
                            message.header.type != MessageType::UDP_ACK ||
                            message.header.sessionId != sessionId ||
                            received.sender.sin_family != AF_INET ||
                            received.sender.sin_addr.s_addr != connected.peer.sin_addr.s_addr ||
                            received.sender.sin_port != htons(udpPort) ||
                            !ack || ack->playerId != playerId || ack->registered != 1)
                        {
                            return PollResult::Failed;
                        }

                        return PollResult::Passed;
                    };

                return WaitFor("Receive UDP_ACK for valid token", std::chrono::seconds(5), pollAck);
            };

        const bool passed = runTest();
        mgr.Shutdown();

        std::cout << (passed ? "[SUITE] PASS\n" : "[SUITE] FAIL\n");
        return passed;
    }

    bool RunListeningShutdown(unsigned short tcpPort, unsigned short udpPort)
    {
        auto& mgr = *CNetworkMgr::GetInst();

        const auto startListening = [&](const char* step)
            {
                if (!CheckRequest(mgr.StartHost(tcpPort, udpPort), "StartHost"))
                    return false;

                NetworkEvent event{};
                return WaitEvent(mgr, NetworkEventType::Listening, event, step);
            };

        const auto shutdown = [&](const char* step)
            {
                std::cout << "[TEST] " << step << std::endl;
                const auto started = std::chrono::steady_clock::now();
                mgr.Shutdown();
                const auto elapsed = std::chrono::steady_clock::now() - started;
                std::cout << "[PASS] " << step << " returned in "
                    << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                    << " ms\n";
            };

        if (!startListening("Listening before shutdown"))
        {
            mgr.Shutdown();
            return false;
        }

        const auto duplicate = mgr.StartHost(tcpPort, udpPort);
        if (duplicate != NetworkResult::AlreadyRunning)
        {
            std::cerr << "[FAIL] Expected AlreadyRunning, result="
                << static_cast<int>(duplicate) << '\n';
            mgr.Shutdown();
            return false;
        }

        std::cout << "[PASS] Duplicate StartHost rejected\n";
        shutdown("Shutdown while listening");
        shutdown("Repeated Shutdown");

        const bool restarted = startListening("Listening again on the same ports");
        if (!restarted)
        {
            mgr.Shutdown();
            return false;
        }

        shutdown("Shutdown after restart");
        std::cout << "[SUITE] PASS\n";
        return true;
    }

    bool RunActiveShutdown(unsigned short tcpPort, unsigned short udpPort)
    {
        WSADATA wsa{};
        const int error = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (error != 0)
            return tcp_test::ReportError("WSAStartup", error);

        auto& mgr = *CNetworkMgr::GetInst();

        std::cout << "=== TCP partial-send shutdown ===\n";
        const bool tcpPassed = RunActiveShutdownCase(mgr, false, tcpPort, udpPort);

        std::cout << "=== UDP batch-send shutdown ===\n";
        const bool udpPassed = RunActiveShutdownCase(mgr, true, tcpPort, udpPort);

        WSACleanup();

        const bool passed = tcpPassed && udpPassed;
        std::cout << (passed ? "[SUITE] PASS\n" : "[SUITE] FAIL\n");
        return passed;
    }

    bool Run(bool host, const std::string& hostIp, unsigned short tcpPort, unsigned short udpPort, TestMode mode)
    {
        auto& mgr = *CNetworkMgr::GetInst();

        for (std::uint32_t round = 1; round <= 2; ++round)
        {
            if (!host && round == 2)
            {
                std::cout << "Host에 두 번째 Listening이 표시되면 Enter를 누르세요.\n";

                std::string input;
                if (!std::getline(std::cin, input))
                    return false;
            }

            std::cout << "\n=== CNetworkMgr 시험 " << round << " ===\n";

            using Access = network::SnapshotBatchTestAccess;

            Access::SendByteTotals sendBytes{};
            const bool measureSend = host && mode == TestMode::Concurrent;

            if (measureSend)
                Access::InstallSendMeasurement(mgr, sendBytes);

            const bool passed = RunRound(mgr, host, hostIp, tcpPort, udpPort, round, mode);
            mgr.Shutdown();

            if (measureSend)
            {
                Access::ClearSendOverrides(mgr);

                std::cout << "[STATS] Socket send bytes"
                    << ", tcp=" << sendBytes.tcpBytes
                    << ", snapshotUdp=" << sendBytes.snapshotUdpBytes << '\n';
            }

            if (!passed)
                return false;
        }

        std::cout << "[SUITE] PASS\n";
        return true;
    }
}
