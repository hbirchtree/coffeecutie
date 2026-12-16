#include "webrtc_signaling.h"

#if defined(USE_NETWORKING) && defined(USE_WEBRTC_TRANSPORT)

#include <GameNetworkingSockets/steam/steamnetworkingsockets.h>

#include <coffee/core/debug/formatting.h>
#include <coffee/core/task_queue/task.h>
#include <nlohmann/json.hpp>
#include <peripherals/identify/system.h>
#include <peripherals/semantic/chunk.h>
#include <peripherals/stl/base64.h>

#include <algorithm>
#include <variant>

#if defined(FEATURE_ENABLE_Net)
#include <coffee/net/net_resource.h>
#endif

#if !defined(COFFEE_WASM) && !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <optional>
#include <random>
#include <thread>

using namespace Coffee::Logging;

namespace webrtc_signaling {

/* A websocket doesn't say why it was refused, the same request over plain
 * HTTP does */
struct GatewayConnectBootstrap::RefusalQuery
{
#if defined(FEATURE_ENABLE_Net) && (defined(USE_CURL) || defined(COFFEE_WASM))
    using clock = std::chrono::steady_clock;

    struct answer_t
    {
        std::atomic_bool done{false};
        unsigned         code{};
        std::string      body;
    };

    std::shared_ptr<answer_t> answer   = std::make_shared<answer_t>();
    clock::time_point         deadline = clock::now() + std::chrono::seconds(3);

    static net::Url url_of(std::string const& signal_url)
    {
        return net::MkUrl(
            "http" + signal_url.substr(2), /* ws to http, wss to https */
            semantic::HTTPAccess::GET | semantic::HTTPAccess::NoRedirect);
    }

    static void keep(answer_t& answer, net::Resource const& request)
    {
        answer.code = request.responseCode();
        if(auto const data = request.data())
            answer.body.assign(
                reinterpret_cast<char const*>(data->view.data()),
                data->view.size());
        answer.done.store(true, std::memory_order_release);
    }

#if defined(USE_CURL)
    /* The shared context belongs to the server list's thread */
    net::curl_context context = std::make_shared<net::curl_data>(
        net::queue_behavior::none, std::chrono::milliseconds(10));
    net::Resource request;

    RefusalQuery(std::string const& signal_url, rq::runtime_queue*)
        : request(context, url_of(signal_url))
    {
        /* Not an address it could parse */
        if(request.request().host.empty())
        {
            answer->done = true;
            return;
        }
        request.keepErrorPayload();
        request.pushAsync(
            http::method_t::get,
            {},
            [this] { keep(*answer, request); },
            [this] { keep(*answer, request); });
    }

    bool done()
    {
        if(!answer->done)
            context->process();
        return answer->done || clock::now() > deadline;
    }
#else
    /* The browser only waits for an answer off the main thread */
    RefusalQuery(std::string const& signal_url, rq::runtime_queue* worker)
    {
        if(!worker)
        {
            answer->done = true;
            return;
        }
        [[maybe_unused]] auto queued = rq::runtime_queue::QueueImmediate(
            worker,
            rq::detail::duration(),
            [answer = answer, url = url_of(signal_url)] {
                net::Resource request(net::create_curl_context(), url);
                if(!request.request().host.empty())
                {
                    request.keepErrorPayload();
                    request.fetch();
                }
                keep(*answer, request);
            });
    }

    bool done()
    {
        return answer->done || clock::now() > deadline;
    }
#endif

    std::string field(char const* name) const
    {
        if(!answer->done.load(std::memory_order_acquire))
            return {};
        auto const json = nlohmann::json::parse(answer->body, nullptr, false);
        if(!json.is_object() || !json.contains(name) || !json[name].is_string())
            return {};
        auto value = json[name].get<std::string>();
        return value.size() <= 200 ? value : std::string();
    }

    /* 400 is what a request for a server that is there gets */
    std::string message() const
    {
        return answer->done && answer->code > 400 ? field("message")
                                                  : std::string();
    }

    /* 421: the server is joined at another gateway */
    std::string gateway() const
    {
        return answer->done && answer->code == 421 ? field("gateway")
                                                   : std::string();
    }
#else
    RefusalQuery(std::string const&, rq::runtime_queue*)
    {
    }
    bool done()
    {
        return true;
    }
    std::string message() const
    {
        return {};
    }
    std::string gateway() const
    {
        return {};
    }
#endif
};

/* Times the gateways a join could be routed through: /gateways lists them,
 * three STUN Binding requests go to each, and the best round trip of each
 * goes out with the join */
struct GatewayConnectBootstrap::GatewayProbe
{
#if defined(FEATURE_ENABLE_Net) && defined(USE_CURL) && !defined(COFFEE_WASM) && !defined(_WIN32)
    using clock = std::chrono::steady_clock;

    struct target_t
    {
        std::string                 id;
        sockaddr_in                 addr{};
        std::optional<clock::duration> best;
    };
    struct sent_t
    {
        size_t            target;
        clock::time_point at;
    };

    net::curl_context     context = std::make_shared<net::curl_data>(net::queue_behavior::none, std::chrono::milliseconds(10));
    net::Resource         list;
    std::string           host;
    bool                  listed{false};
    bool                  listFailed{false};
    int                   sock{-1};
    std::vector<target_t> targets;
    std::map<std::array<uint8_t, 12>, sent_t> sent;
    int                   rounds{0};

    static std::string listUrl(std::string const& gateway)
    {
        for(auto [from, to] : {std::pair{"wss://", "https://"}, std::pair{"ws://", "http://"}})
            if(gateway.starts_with(from))
                return to + gateway.substr(std::string_view(from).size()) + "/gateways";
        return {};
    }

    explicit GatewayProbe(std::string const& gateway)
        : list(context, net::MkUrl(listUrl(gateway), semantic::HTTPAccess::GET | semantic::HTTPAccess::NoRedirect))
    {
        auto rest = gateway.substr(gateway.find("://") + 3);
        host      = rest.substr(0, rest.find_first_of(":/"));
        if(list.request().host.empty() || host.empty())
        {
            listFailed = true;
            return;
        }
        list.pushAsync(
            http::method_t::get, {}, [this] { listed = true; }, [this] { listFailed = true; });
    }

    ~GatewayProbe()
    {
        if(sock >= 0)
            ::close(sock);
    }

    static std::optional<sockaddr_in> resolve(std::string const& host, std::string const& port)
    {
        addrinfo hints{};
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* found   = nullptr;
        if(::getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0 || !found)
            return std::nullopt;
        auto addr = *reinterpret_cast<sockaddr_in*>(found->ai_addr);
        ::freeaddrinfo(found);
        return addr;
    }

    void startProbes()
    {
        auto const data = list.data();
        if(list.responseCode() != 200 || !data)
            return;
        auto const json = nlohmann::json::parse(
            std::string_view(reinterpret_cast<char const*>(data->view.data()), data->view.size()), nullptr, false);
        if(!json.is_object() || !json.contains("gateways") || !json["gateways"].is_array())
            return;
        for(auto const& entry : json["gateways"])
        {
            if(!entry.is_object() || !entry.contains("id") || !entry.contains("probe") ||
               !entry["id"].is_string() || !entry["probe"].is_string() || targets.size() >= 16)
                continue;
            auto probe = entry["probe"].get<std::string>();
            auto colon = probe.rfind(':');
            if(colon == std::string::npos)
                continue;
            auto addr = resolve(colon == 0 ? host : probe.substr(0, colon), probe.substr(colon + 1));
            if(addr)
                targets.push_back({entry["id"].get<std::string>(), *addr});
        }
        sock = ::socket(AF_INET, SOCK_DGRAM, 0);
        if(sock < 0 || targets.empty())
            return;
        ::fcntl(sock, F_SETFL, ::fcntl(sock, F_GETFL) | O_NONBLOCK);
    }

    void sendProbes()
    {
        static std::mt19937 rng{std::random_device{}()};
        for(size_t i = 0; i < targets.size(); ++i)
        {
            std::array<uint8_t, 20> req{0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
            std::array<uint8_t, 12> txid;
            for(auto& b : txid)
                b = static_cast<uint8_t>(rng());
            std::copy(txid.begin(), txid.end(), req.begin() + 8);
            sent[txid] = {i, clock::now()};
            ::sendto(sock, req.data(), req.size(), 0, reinterpret_cast<sockaddr const*>(&targets[i].addr), sizeof(sockaddr_in));
        }
    }

    void readReplies()
    {
        std::array<uint8_t, 512> buf;
        while(true)
        {
            auto n = ::recv(sock, buf.data(), buf.size(), 0);
            if(n < 20)
                return;
            auto const arrived = clock::now();
            if(buf[0] != 0x01 || buf[1] != 0x01)
                continue;
            std::array<uint8_t, 12> txid;
            std::copy(buf.begin() + 8, buf.begin() + 20, txid.begin());
            auto it = sent.find(txid);
            if(it == sent.end())
                continue;
            auto  rtt  = arrived - it->second.at;
            auto& best = targets[it->second.target].best;
            if(!best || rtt < *best)
                best = rtt;
            sent.erase(it);
        }
    }

    /* Blocking, on the shared worker: the list, then three probes to
     * each gateway and up to 300 ms for their replies */
    void run()
    {
        auto const until = clock::now() + std::chrono::milliseconds(1500);
        while(!listed && !listFailed && clock::now() < until)
        {
            context->process();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if(!listed)
            return;
        startProbes();
        if(sock < 0 || targets.empty())
            return;
        for(rounds = 0; rounds < 3; ++rounds)
            sendProbes();
        auto const replies = clock::now() + std::chrono::milliseconds(300);
        while(!sent.empty())
        {
            auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(replies - clock::now()).count();
            pollfd     ready{sock, POLLIN, 0};
            if(left <= 0 || ::poll(&ready, 1, static_cast<int>(left)) <= 0)
                break;
            readReplies();
        }
    }

    std::string why() const
    {
        if(listFailed || (listed && list.responseCode() != 200))
            return fmt::format("no gateway list ({})", list.responseCode());
        if(!listed)
            return "the gateway list took too long";
        return fmt::format("none of {} gateways answered in time ({} rounds)", targets.size(), rounds);
    }

    std::string hints() const
    {
        std::string out;
        for(auto const& t : targets)
            if(t.best)
                out += fmt::format(
                    "{}{}:{:.2f}", out.empty() ? "" : ",", t.id,
                    std::chrono::duration<double, std::milli>(*t.best).count());
        return out;
    }
#else
    explicit GatewayProbe(std::string const&)
    {
    }
    void run()
    {
    }
    std::string why() const
    {
        return "not on this platform";
    }
    std::string hints() const
    {
        return {};
    }
#endif
};

/* What the probe job hands back to the main thread */
struct GatewayConnectBootstrap::ProbeResult
{
    std::mutex  mutex;
    bool        done{false};
    std::string hints, why;
};

GatewayConnectBootstrap::GatewayConnectBootstrap(
    std::string gatewayUrl, std::string serverId, WebrtcAuth auth, rq::runtime_queue* worker)
    : m_gatewayUrl(std::move(gatewayUrl))
    , m_serverId(std::move(serverId))
    , m_auth(std::move(auth))
    , m_worker(worker)
{
}

void install_rtc_logger()
{
    static std::once_flag rtc_logger;
    std::call_once(rtc_logger, [] {
        rtc::InitLogger(
            rtc::LogLevel::Warning, [](rtc::LogLevel, std::string message) {
                cWarning("libdatachannel: {}", message);
            });
    });
}

std::shared_ptr<rtc::WebSocket> make_websocket()
{
#if defined(COFFEE_WASM)
    /* The browser checks certificates */
    return std::make_shared<rtc::WebSocket>();
#else
    rtc::WebSocketConfiguration config;
    if(auto const* bundle = std::getenv("SSL_CERT_FILE"))
        config.caCertificatePemFile = bundle;
    return std::make_shared<rtc::WebSocket>(std::move(config));
#endif
}

/* The callbacks capture the owner, whose mutex dies before these members do,
 * and they may still fire from libdatachannel's threads. What GNS took is left
 * alone: it installs its own callbacks */
static void reset_owned_callbacks(
    std::shared_ptr<rtc::WebSocket> const&      ws,
    std::shared_ptr<rtc::PeerConnection> const& pc,
    bool                                        pc_taken,
    std::shared_ptr<rtc::DataChannel> const&    dc,
    bool                                        dc_taken)
{
#if !defined(COFFEE_WASM)
    if(ws)
        ws->resetCallbacks();
    if(dc && !dc_taken)
        dc->resetCallbacks();
    if(pc && !pc_taken)
        pc->resetCallbacks();
#endif
}

GatewayConnectBootstrap::~GatewayConnectBootstrap()
{
    reset_owned_callbacks(m_ws, m_pc, m_peerConnectionTaken, m_dc, m_dataChannelTaken);
}

void GatewayConnectBootstrap::Start()
{
    install_rtc_logger();
    rtc::Configuration config;
#if !defined(COFFEE_WASM)
    config.iceServers.emplace_back("stun:stun.l.google.com:19302");
#endif

    m_pc = std::make_shared<rtc::PeerConnection>(config);

    rtc::Reliability reliability;
    reliability.unordered      = true;
    reliability.maxRetransmits = 0;
    rtc::DataChannelInit dcInit;
    dcInit.reliability = reliability;
    m_dc               = m_pc->createDataChannel("gns", dcInit);

    m_dc->onOpen([this]() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_dataChannelOpen = true;
    });
    m_dc->onError([this](std::string error) {
        cWarning("webrtc_signaling: data channel error: {}", error);
        fail("the connection to the server failed: " + error);
    });

    m_pc->onGatheringStateChange(
        [this](rtc::PeerConnection::GatheringState state) {
            if(state != rtc::PeerConnection::GatheringState::Complete)
                return;
            auto desc = m_pc->localDescription();
            if(!desc)
            {
                cWarning(
                    "webrtc_signaling: gathering complete but no local "
                    "description");
                fail("no network route could be set up");
                return;
            }
#if !defined(COFFEE_WASM)
            /* Which of our addresses the server may reach us on; the browser
             * keeps them to itself */
            for(auto const& candidate : desc->candidates())
                cDebug("webrtc_signaling: local candidate {}", std::string(candidate));
#endif
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_pendingOfferSdp   = std::string(*desc);
                m_gatheringComplete = true;
            }
            maybeSendOffer();
        });
    m_pc->onStateChange([this](rtc::PeerConnection::State state) {
        if(state == rtc::PeerConnection::State::Failed ||
           state == rtc::PeerConnection::State::Closed)
            fail("no network route to the server could be found");
    });

    m_ws = make_websocket();
    m_ws->onOpen([this]() { onWebSocketOpen(); });
    m_ws->onMessage([this](rtc::message_variant data) {
        if(!std::holds_alternative<std::string>(data))
        {
            cWarning(
                "webrtc_signaling: ignoring unexpected binary signal "
                "message");
            return;
        }
        onWebSocketMessage(std::get<std::string>(data));
    });
    m_ws->onError([this](std::string error) {
        cWarning("webrtc_signaling: signaling websocket error: {}", error);
        fail("couldn't reach the gateway (" + error + ")");
    });
    /* Without an error when the gateway drops it */
    m_ws->onClosed([this]() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if(m_haveSessionId)
                return;
        }
        fail("the gateway closed the connection");
    });

    if(!m_worker)
    {
        m_ws->open(signalUrl());
        return;
    }
    /* Opened once the probe is done, see Failed() */
    m_probe      = std::make_shared<ProbeResult>();
    m_probeStart = std::chrono::steady_clock::now();
    [[maybe_unused]] auto queued = rq::runtime_queue::QueueImmediate(
        m_worker, rq::detail::duration(), [result = m_probe, gateway = m_gatewayUrl] {
            GatewayProbe probe(gateway);
            probe.run();
            std::lock_guard<std::mutex> lock(result->mutex);
            result->hints = probe.hints();
            result->why   = probe.why();
            result->done  = true;
        });
}

std::string GatewayConnectBootstrap::signalUrl() const
{
    if(m_serverId.empty())
        return m_gatewayUrl + "/signal";
    return m_gatewayUrl + "/signal?server=" + m_serverId + (m_rttHints.empty() ? "" : "&rtt=" + m_rttHints);
}

void GatewayConnectBootstrap::onWebSocketOpen()
{
#if !defined(COFFEE_WASM)
    /* Triggers offer creation + ICE gathering (see onGatheringStateChange
     * above for where the offer actually gets sent) -- libdatachannel
     * needs this explicit call; datachannel-wasm has no such method at
     * all, gathering starts implicitly as soon as createDataChannel() ran
     * in Start(), well before the socket is even open (its JS glue wires
     * the standard onnegotiationneeded -> createOffer ->
     * setLocalDescription dance internally). See maybeSendOffer()'s
     * comment for why checking both flags there, rather than relying on
     * a fixed ordering, is what actually makes this platform difference
     * safe to ignore everywhere else. */
    m_pc->setLocalDescription();
#endif
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_wsOpen = true;
    }
    maybeSendOffer();
}

void GatewayConnectBootstrap::maybeSendOffer()
{
    std::string sdp;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if(!m_gatheringComplete || !m_wsOpen || m_offerSent)
            return;
        m_offerSent = true;
        sdp         = m_pendingOfferSdp;
    }
    nlohmann::json offer{
        {"type", "offer"},
        {"sdp", sdp},
    };
    sendJSON(offer.dump());
}

void GatewayConnectBootstrap::onWebSocketMessage(std::string const& text)
{
    cDebug("Gateway message: {}", text);
    nlohmann::json msg;
    try
    {
        msg = nlohmann::json::parse(text);
    } catch(nlohmann::json::parse_error const& e)
    {
        cWarning(
            "webrtc_signaling: failed to parse signal message: {}", e.what());
        return;
    }

    auto type = msg.value("type", std::string());
    if(type == "answer")
    {
        auto sdp       = msg.value("sdp", std::string());
        auto sessionId = msg.value("sessionId", std::string());
        /* What kind of server the gateway routed us to -- not what we
         * speak, which is this DataChannel either way. */
        std::vector<std::string> transports;
        if(auto it = msg.find("serverTransports");
           it != msg.end() && it->is_array())
            transports = it->get<std::vector<std::string>>();
        auto metadata = msg.value("metadata", std::string());
        if(sdp.empty() || sessionId.empty())
        {
            cWarning("webrtc_signaling: malformed answer message");
            fail("the gateway sent a malformed answer");
            return;
        }
        m_pc->setRemoteDescription(rtc::Description(sdp, "answer"));
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessionId        = std::move(sessionId);
        m_serverTransports = std::move(transports);
        if(auto leg = msg.value("serverRttMs", 0.0); leg > 0.0)
            m_serverLegMs = leg;
        if(!metadata.empty())
        {
            try
            {
                m_metadata = nlohmann::json::parse(metadata);
            } catch(nlohmann::json::parse_error const& e)
            {
                cWarning(
                    "webrtc_signaling: failed to parse metadata from answer: "
                    "{}",
                    e.what());
            }
        }
        m_haveSessionId = true;
    } else if(type == "gns-rendezvous")
    {
        auto data = msg.value("data", std::string());
        auto raw  = b64::decode(data);
        if(raw.empty())
        {
            cWarning("webrtc_signaling: empty gns-rendezvous payload");
            return;
        }
        /* Threading: ReceivedP2PCustomSignal is documented as safe to
         * call any time, from any thread -- see
         * ISteamNetworkingConnectionSignaling::SendSignal's own doc
         * comment, which describes the same contract for the other
         * direction of this same rendezvous exchange. */
        SteamNetworkingSockets()->ReceivedP2PCustomSignal(
            raw.data(), static_cast<int>(raw.size()), nullptr);
    } else if(type == "error")
    {
        cWarning(
            "webrtc_signaling: gateway error: {}",
            msg.value("data", std::string()));
        fail("the gateway refused: " + msg.value("data", std::string()));
    } else
    {
        cWarning("webrtc_signaling: unexpected signal message type {}", type);
    }
}

std::vector<std::string> GatewayConnectBootstrap::ServerTransports() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_serverTransports;
}

bool GatewayConnectBootstrap::ServerSupports(std::string_view transport) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::find(
               m_serverTransports.begin(),
               m_serverTransports.end(),
               transport) != m_serverTransports.end();
}

nlohmann::json GatewayConnectBootstrap::Metadata() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_metadata;
}

std::optional<double> GatewayConnectBootstrap::ServerLegMs() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_serverLegMs;
}

void GatewayConnectBootstrap::sendJSON(std::string const& json)
{
    if(!m_ws->send(json))
        cWarning("webrtc_signaling: failed to send signal message");
}

bool GatewayConnectBootstrap::Ready() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_haveSessionId && m_dataChannelOpen && !m_failed;
}



bool GatewayConnectBootstrap::Failed()
{
    if(m_probe)
    {
        std::string hints, why = "the background worker took too long";
        {
            std::lock_guard<std::mutex> lock(m_probe->mutex);
            /* A worker busy with a map load doesn't hold the join up */
            if(!m_probe->done && std::chrono::steady_clock::now() - m_probeStart < std::chrono::seconds(2))
                return false;
            if(m_probe->done)
                hints = m_probe->hints, why = m_probe->why;
        }
        m_rttHints = std::move(hints);
        cDebug("webrtc_signaling: gateway round trips: {}", m_rttHints.empty() ? why : m_rttHints);
        m_probe.reset();
        m_ws->open(signalUrl());
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if(!m_failed || m_wsOpen)
            return m_failed;
    }
    if(!m_refusal)
        m_refusal = std::make_unique<RefusalQuery>(signalUrl(), m_worker);
    if(!m_refusal->done())
        return false;
    if(auto why = m_refusal->message(); !why.empty())
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_error = std::move(why);
    }
    auto next = m_refusal->gateway();
    bool const secure = m_gatewayUrl.starts_with("wss://");
    if(next.starts_with("wss://") || (!secure && next.starts_with("ws://")))
        m_redirect = std::move(next);
    return true;
}

std::string GatewayConnectBootstrap::Redirect() const
{
    return m_redirect;
}

std::string GatewayConnectBootstrap::Error() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_error;
}

void GatewayConnectBootstrap::fail(std::string why)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if(!m_failed)
        m_error = std::move(why);
    m_failed = true;
}

std::shared_ptr<rtc::PeerConnection> GatewayConnectBootstrap::
    TakePeerConnection()
{
    if(m_peerConnectionTaken)
        cWarning(
            "webrtc_signaling: TakePeerConnection() called more than once");
    m_peerConnectionTaken = true;
    return m_pc;
}

std::shared_ptr<rtc::DataChannel> GatewayConnectBootstrap::TakeDataChannel()
{
    if(m_dataChannelTaken)
        cWarning("webrtc_signaling: TakeDataChannel() called more than once");
    m_dataChannelTaken = true;
    return m_dc;
}

bool GatewayConnectBootstrap::SendSignal(
    HSteamNetConnection /*hConn*/,
    const SteamNetConnectionInfo_t& /*info*/,
    const void* pMsg,
    int         cbMsg)
{
    std::string sessionId;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        sessionId = m_sessionId;
    }
    if(sessionId.empty())
    {
        /* Can't happen in practice: GNS only calls SendSignal after
         * ConnectP2PWebRTCDataChannel has been handed this object, which
         * only happens once Ready() -- which requires m_haveSessionId. */
        cWarning("webrtc_signaling: SendSignal with no session ID yet");
        return false;
    }

    auto data = b64::encode<const char>(
        semantic::Span<const char>(reinterpret_cast<const char*>(pMsg), cbMsg));

    nlohmann::json rendezvous{
        {"type", "gns-rendezvous"},
        {"sessionId", sessionId},
        {"data", data},
    };
    return m_ws->send(rendezvous.dump());
}

void GatewayConnectBootstrap::Release()
{
    if(m_ws)
    {
        m_ws->onClosed(nullptr);
        m_ws->close();
    }
    delete this;
}

/* ==================== GatewayAcceptSignaling ==================== */

GatewayAcceptSignaling::GatewayAcceptSignaling(
    GatewayServerRegistration* owner,
    std::string                sessionId,
    std::string                hostToken,
    std::string                dataChannelGatewayUrl,
    HSteamNetConnection        hConn)
    : m_owner(owner)
    , m_sessionId(std::move(sessionId))
    , m_hostToken(std::move(hostToken))
    , m_gatewayUrl(std::move(dataChannelGatewayUrl))
    , m_hConn(hConn)
{
}

GatewayAcceptSignaling::~GatewayAcceptSignaling()
{
    reset_owned_callbacks(m_ws, m_pc, m_peerConnectionTaken, m_dc, m_dataChannelTaken);
}

void GatewayAcceptSignaling::Start()
{
    m_started = true;
    rtc::Configuration config;
#if !defined(COFFEE_WASM)
    config.iceServers.emplace_back("stun:stun.l.google.com:19302");
#endif
    m_pc = std::make_shared<rtc::PeerConnection>(config);

    /* The host-role dial offers, as a client's does. No gns-rendezvous
     * flows over this socket; that goes over m_owner's /server-signal
     * (see SendSignal below). */
    rtc::Reliability reliability;
    reliability.unordered      = true;
    reliability.maxRetransmits = 0;
    rtc::DataChannelInit dcInit;
    dcInit.reliability = reliability;
    m_dc               = m_pc->createDataChannel("gns", dcInit);

    m_dc->onOpen([this]() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_dataChannelOpen = true;
    });
    m_dc->onError([this](std::string error) {
        cWarning("webrtc_signaling (accept): data channel error: {}", error);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_failed = true;
    });

    m_pc->onGatheringStateChange(
        [this](rtc::PeerConnection::GatheringState state) {
            if(state != rtc::PeerConnection::GatheringState::Complete)
                return;
            auto desc = m_pc->localDescription();
            if(!desc)
            {
                cWarning(
                    "webrtc_signaling (accept): gathering complete but no "
                    "local description");
                std::lock_guard<std::mutex> lock(m_mutex);
                m_failed = true;
                return;
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_pendingOfferSdp   = std::string(*desc);
                m_gatheringComplete = true;
            }
            maybeSendOffer();
        });
    m_pc->onStateChange([this](rtc::PeerConnection::State state) {
        if(state == rtc::PeerConnection::State::Failed ||
           state == rtc::PeerConnection::State::Closed)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_failed = true;
        }
    });

    m_ws = make_websocket();
    m_ws->onOpen([this]() {
#if !defined(COFFEE_WASM)
        /* See GatewayConnectBootstrap::onWebSocketOpen's comment -- same
         * native-vs-wasm gathering-trigger divergence applies here. */
        m_pc->setLocalDescription();
#endif
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_wsOpen = true;
        }
        maybeSendOffer();
    });
    m_ws->onMessage([this](rtc::message_variant data) {
        if(!std::holds_alternative<std::string>(data))
        {
            cWarning(
                "webrtc_signaling (accept): ignoring unexpected "
                "binary transport message");
            return;
        }
        onWebSocketMessage(std::get<std::string>(data));
    });
    m_ws->onError([this](std::string error) {
        cWarning(
            "webrtc_signaling (accept): transport websocket error: {}", error);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_failed = true;
    });
    m_ws->open(
        m_gatewayUrl + "/signal?role=host&session=" + m_sessionId +
        "&token=" + m_hostToken);
}

void GatewayAcceptSignaling::maybeSendOffer()
{
    std::string sdp;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if(!m_gatheringComplete || !m_wsOpen || m_offerSent)
            return;
        m_offerSent = true;
        sdp         = m_pendingOfferSdp;
    }
    nlohmann::json offer{
        {"type", "offer"},
        {"sdp", sdp},
    };
    if(!m_ws->send(offer.dump()))
        cWarning("webrtc_signaling (accept): failed to send offer");
}

void GatewayAcceptSignaling::onWebSocketMessage(std::string const& text)
{
    nlohmann::json msg;
    try
    {
        msg = nlohmann::json::parse(text);
    } catch(nlohmann::json::parse_error const& e)
    {
        cWarning(
            "webrtc_signaling (accept): failed to parse transport message: {}",
            e.what());
        return;
    }

    auto type = msg.value("type", std::string());
    if(type == "answer")
    {
        auto sdp = msg.value("sdp", std::string());
        if(sdp.empty())
        {
            cWarning("webrtc_signaling (accept): malformed answer message");
            std::lock_guard<std::mutex> lock(m_mutex);
            m_failed = true;
            return;
        }
        m_pc->setRemoteDescription(rtc::Description(sdp, "answer"));
        /* Nothing else in the answer is needed: rendezvous for this
         * connection goes over m_owner's /server-signal, under the
         * client's session ID. */
    } else if(type == "error")
    {
        cWarning(
            "webrtc_signaling (accept): gateway error: {}",
            msg.value("data", std::string()));
        std::lock_guard<std::mutex> lock(m_mutex);
        m_failed = true;
    } else
    {
        cWarning(
            "webrtc_signaling (accept): unexpected transport message type {}",
            type);
    }
}

bool GatewayAcceptSignaling::Ready() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_dataChannelOpen && !m_failed;
}

bool GatewayAcceptSignaling::Failed() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_failed;
}

std::shared_ptr<rtc::PeerConnection> GatewayAcceptSignaling::
    TakePeerConnection()
{
    if(m_peerConnectionTaken)
        cWarning(
            "webrtc_signaling (accept): TakePeerConnection() called more than "
            "once");
    m_peerConnectionTaken = true;
    return m_pc;
}

std::shared_ptr<rtc::DataChannel> GatewayAcceptSignaling::TakeDataChannel()
{
    if(m_dataChannelTaken)
        cWarning(
            "webrtc_signaling (accept): TakeDataChannel() called more than "
            "once");
    m_dataChannelTaken = true;
    return m_dc;
}

bool GatewayAcceptSignaling::SendSignal(
    HSteamNetConnection /*hConn*/,
    const SteamNetConnectionInfo_t& /*info*/,
    const void* pMsg,
    int         cbMsg)
{
    auto data = b64::encode<const char>(
        semantic::Span<const char>(reinterpret_cast<const char*>(pMsg), cbMsg));
    return m_owner->SendOverServerSignal(m_sessionId, data);
}

void GatewayAcceptSignaling::Release()
{
    m_owner->RemovePendingAccept(this);
    if(m_ws)
        m_ws->close();
    delete this;
}

/* ==================== GatewayServerRegistration ==================== */

GatewayServerRegistration::GatewayServerRegistration(
    std::string              gatewayUrl,
    std::string              serverId,
    Ed25519Key               key,
    ISteamNetworkingSockets* sockets)
    : m_gatewayUrl(std::move(gatewayUrl))
    , m_serverId(std::move(serverId))
    , m_key(std::move(key))
    , m_sockets(sockets)
{
}

GatewayServerRegistration::~GatewayServerRegistration()
{
    if(m_ws)
        m_ws->close();
}

void GatewayServerRegistration::Start()
{
    m_ws = make_websocket();
    m_ws->onOpen([this] {
        cDebug("webrtc_signaling: connected to gateway /server-signal");
        sendRegister();
    });
    m_ws->onMessage([this](rtc::message_variant data) {
        if(!std::holds_alternative<std::string>(data))
        {
            cWarning(
                "webrtc_signaling: ignoring unexpected binary "
                "server-signal message");
            return;
        }
        onWebSocketMessage(std::get<std::string>(data));
    });
    m_ws->onError([this](std::string error) {
        cWarning("webrtc_signaling: server-signal websocket error: {}", error);
        std::lock_guard<std::mutex> lock(m_mutex);
        if(m_error.empty())
            m_error = "couldn't reach the gateway (" + error + ")";
    });
    m_ws->open(m_gatewayUrl + "/server-signal");
}

void GatewayServerRegistration::sendRegister()
{
    nlohmann::json register_msg{
        {"type", "register"},
        {"serverId", ServerId()},
        {"publicKey", m_key.public_key_base64()},
        {"serverTransports", nlohmann::json::array({"webrtc"})},
    };
    if(!m_ws->send(register_msg.dump()))
        cWarning("webrtc_signaling: failed to send register");
}

void GatewayServerRegistration::sendHeartbeat()
{
    nlohmann::json heartbeat{{"type", "heartbeat"}};
    if(!m_ws->send(heartbeat.dump()))
        cWarning("webrtc_signaling: failed to send heartbeat");
}

bool GatewayServerRegistration::Active() const
{
    std::lock_guard<std::mutex> lock(
        const_cast<GatewayServerRegistration*>(this)->m_mutex);
    return m_active;
}

std::string GatewayServerRegistration::ServerId() const
{
    std::lock_guard<std::mutex> lock(
        const_cast<GatewayServerRegistration*>(this)->m_mutex);
    return m_serverId;
}

bool GatewayServerRegistration::Failed() const
{
    std::lock_guard<std::mutex> lock(
        const_cast<GatewayServerRegistration*>(this)->m_mutex);
    return !m_error.empty();
}

std::string GatewayServerRegistration::Error() const
{
    std::lock_guard<std::mutex> lock(
        const_cast<GatewayServerRegistration*>(this)->m_mutex);
    return m_error;
}

void GatewayServerRegistration::onWebSocketMessage(std::string const& text)
{
    nlohmann::json msg;
    try
    {
        msg = nlohmann::json::parse(text);
    } catch(nlohmann::json::parse_error const& e)
    {
        cWarning(
            "webrtc_signaling: failed to parse server-signal message: {}",
            e.what());
        return;
    }

    auto type = msg.value("type", std::string());
    if(type == "gns-rendezvous")
    {
        auto sessionId = msg.value("sessionId", std::string());
        auto raw       = b64::decode(msg.value("data", std::string()));
        if(sessionId.empty() || raw.empty())
        {
            cWarning(
                "webrtc_signaling: malformed gns-rendezvous from "
                "server-signal");
            return;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_incoming.push_back(IncomingSignal{
            .sessionId = std::move(sessionId),
            .hostToken = msg.value("hostToken", std::string()),
            .raw       = std::string(
                reinterpret_cast<char const*>(raw.data()), raw.size()),
        });
    } else if(type == "register-pending")
    {
        /* The gateway's challenge: its nonce signed bound to our id, so the
         * id is registered under our key and no other */
        if(auto assigned = msg.value("serverId", std::string()); !assigned.empty())
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if(m_serverId.empty())
                m_serverId = assigned;
        }
        auto nonceHex   = msg.value("nonce", std::string());
        auto nonceBytes = hex_decode(nonceHex);
        if(nonceBytes.empty())
        {
            cWarning("webrtc_signaling: register-pending carried no nonce");
            return;
        }
        std::string nonce(nonceBytes.begin(), nonceBytes.end());
        auto        signature =
            m_key.sign(gateway_registration_challenge(ServerId(), nonce));
        if(signature.empty())
        {
            cWarning(
                "webrtc_signaling: failed to sign the registration challenge");
            return;
        }
        nlohmann::json response{
            {"type", "challenge-response"},
            {"serverId", ServerId()},
            {"nonce", nonceHex},
            {"signature",
             b64::encode(
                 semantic::Span<const uint8_t>(
                     signature.data(), signature.size()))},
        };
        if(!m_ws->send(response.dump()))
            cWarning("webrtc_signaling: failed to send challenge-response");
    } else if(type == "register-active")
    {
        auto trackingId = msg.value("serverTrackingId", std::string());
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_active     = true;
            m_trackingId = trackingId;
        }
        cDebug(
            "webrtc_signaling: registration active for serverId={} [{}] "
            "(webrtc-hosted)",
            ServerId(),
            trackingId.empty() ? "no tracking id" : trackingId);
    } else if(type == "error")
    {
        cWarning(
            "webrtc_signaling: gateway error: {}",
            msg.value("data", std::string()));
        /* Once active, an error is about one message, not the registration */
        std::lock_guard<std::mutex> lock(m_mutex);
        if(!m_active && m_error.empty())
            m_error = "the gateway refused to host the game: " + msg.value("data", std::string());
    } else
    {
        cWarning(
            "webrtc_signaling: unexpected server-signal message type {}", type);
    }
}

ISteamNetworkingConnectionSignaling* GatewayServerRegistration::
    OnConnectRequest(
        HSteamNetConnection hConn, const SteamNetworkingIdentity&, int)
{
    std::string sessionId, hostToken;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        sessionId = m_pendingSessionId;
        hostToken = m_pendingHostToken;
    }
    if(sessionId.empty())
    {
        /* Shouldn't happen in practice (see onWebSocketMessage), but per
         * the interface's own doc comment, returning nullptr here is the
         * SAFE default anyway -- silently ignoring an unroutable request
         * rather than actively rejecting it. */
        cWarning(
            "webrtc_signaling: OnConnectRequest with no pending session ID");
        return nullptr;
    }

    auto* accept = new GatewayAcceptSignaling(
        this, sessionId, hostToken, m_gatewayUrl, hConn);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pendingAccepts.push_back(accept);
    }
    return accept;
}

void GatewayServerRegistration::SendRejectionSignal(
    const SteamNetworkingIdentity&, const void*, int)
{
    /* Not implemented in v1 -- OnConnectRequest only ever returns nullptr
     * on the "no session ID" edge case above, which GNS treats as silent
     * ignore, not active rejection (this callback is for the latter). */
}

bool GatewayServerRegistration::SendOverServerSignal(
    std::string const& sessionId, std::string const& data)
{
    if(!m_ws)
        return false;
    nlohmann::json rendezvous{
        {"type", "gns-rendezvous"},
        {"sessionId", sessionId},
        {"data", data},
    };
    /* Queued: PollPendingAccepts() sends it from the tick thread. */
    std::lock_guard<std::mutex> lock(m_mutex);
    m_outgoing.push_back(rendezvous.dump());
    return true;
}

/* Feeds queued rendezvous into GNS from the tick thread. */
void GatewayServerRegistration::drainIncomingSignals()
{
    std::vector<IncomingSignal> incoming;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        incoming.swap(m_incoming);
    }
    for(auto& signal : incoming)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_pendingSessionId = signal.sessionId;
            m_pendingHostToken = signal.hostToken;
        }
        m_sockets->ReceivedP2PCustomSignal(
            signal.raw.data(), static_cast<int>(signal.raw.size()), this);
    }
}

void GatewayServerRegistration::flushOutgoingSignals()
{
    std::vector<std::string> outgoing;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        outgoing.swap(m_outgoing);
    }
    for(auto const& payload : outgoing)
    {
        if(!m_ws || !m_ws->send(payload))
            cWarning(
                "webrtc_signaling: failed to send queued rendezvous message");
    }
}

void GatewayServerRegistration::RemovePendingAccept(
    GatewayAcceptSignaling* accept)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto                        it =
        std::find(m_pendingAccepts.begin(), m_pendingAccepts.end(), accept);
    if(it != m_pendingAccepts.end())
        m_pendingAccepts.erase(it);
}

void GatewayServerRegistration::PollPendingAccepts()
{
    constexpr std::chrono::seconds kHeartbeatInterval{10};
    bool                           sendBeat = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto                        now = std::chrono::steady_clock::now();
        if(m_active && now - m_lastHeartbeat >= kHeartbeatInterval)
        {
            m_lastHeartbeat = now;
            sendBeat        = true;
        }
    }
    if(sendBeat)
        sendHeartbeat();

    pollDirectRouteTakeover();
    flushOutgoingSignals();

    drainIncomingSignals();

    std::vector<GatewayAcceptSignaling*> pending;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pending = m_pendingAccepts;
    }

    std::vector<GatewayAcceptSignaling*> ready, failed;
    for(auto* accept : pending)
    {
        if(!accept->Started())
        {
            /* First tick after OnConnectRequest handed us this one --
             * safe to touch libdatachannel from here. */
            accept->Start();
            continue;
        }
        if(accept->Failed())
            failed.push_back(accept);
        else if(accept->Ready())
            ready.push_back(accept);
    }
    if(!ready.empty() || !failed.empty())
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::erase_if(m_pendingAccepts, [&](GatewayAcceptSignaling* accept) {
            return std::find(ready.begin(), ready.end(), accept) !=
                       ready.end() ||
                   std::find(failed.begin(), failed.end(), accept) !=
                       failed.end();
        });
    }
    for(auto* accept : failed)
    {
        cWarning(
            "webrtc_signaling: accept-side DataChannel bootstrap failed for "
            "connection {}",
            accept->Connection());
        m_sockets->CloseConnection(accept->Connection(), 0, nullptr, false);
    }
    for(auto* accept : ready)
    {
        auto hConn     = accept->Connection();
        auto sessionId = accept->SessionId();
        auto pc        = accept->TakePeerConnection();
        auto dc        = accept->TakeDataChannel();
        if(!m_sockets->AcceptP2PWebRTCDataChannel(hConn, pc, dc))
        {
            cWarning(
                "webrtc_signaling: AcceptP2PWebRTCDataChannel failed for "
                "connection {}",
                hConn);
            m_sockets->CloseConnection(hConn, 0, nullptr, false);
            continue;
        }
        if(m_sockets->AcceptConnection(hConn) != k_EResultOK)
        {
            cWarning(
                "webrtc_signaling: AcceptConnection failed for connection {}",
                hConn);
            m_sockets->CloseConnection(hConn, 0, nullptr, false);
            continue;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessionIdByConnection[hConn] = std::move(sessionId);
    }
}

void GatewayServerRegistration::NotifyGNSConnected(HSteamNetConnection hConn)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if(m_sessionIdByConnection.count(hConn) == 0)
        return; // Not a connection accepted through this registration.
    m_directRouteTicks.emplace(hConn, 0);
}

/* GNS keeps competing transports per P2P connection and switches to the
 * best one; the relayed DataChannel deliberately scores below any usable
 * direct UDP route, so between two native peers ICE takes over shortly
 * after connecting. That is exactly when the gateway's relay stops being
 * needed -- and the only time it is safe to say so, since for a browser
 * peer the relay never stops being the transport.
 *
 * GNS has no public "which transport is selected" accessor, but it names
 * the connection after it ("[#123 P2P WebRTC vport 0]" vs "... P2P ICE
 * ..."), which is what m_szConnectionDescription carries. */
void GatewayServerRegistration::pollDirectRouteTakeover()
{
    std::vector<std::pair<HSteamNetConnection, std::string>> watched;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for(auto const& [hConn, ticks] : m_directRouteTicks)
        {
            if(m_relayRetired.count(hConn))
                continue;
            auto it = m_sessionIdByConnection.find(hConn);
            if(it == m_sessionIdByConnection.end())
                continue;
            watched.emplace_back(hConn, it->second);
        }
    }
    if(watched.empty())
        return;

    std::vector<std::string> retiredSessions;
    for(auto const& [hConn, sessionId] : watched)
    {
        SteamNetConnectionInfo_t info{};
        if(!m_sockets->GetConnectionInfo(hConn, &info))
            continue;
        std::string_view description(info.m_szConnectionDescription);
        bool onRelay = description.find("WebRTC") != std::string_view::npos;

        std::lock_guard<std::mutex> lock(m_mutex);
        auto                        tick = m_directRouteTicks.find(hConn);
        if(tick == m_directRouteTicks.end() || m_relayRetired.count(hConn))
            continue;
        if(info.m_eState != k_ESteamNetworkingConnectionState_Connected ||
           onRelay)
        {
            tick->second = 0;
            continue;
        }
        if(++tick->second < 2)
            continue; // description is briefly transport-less mid-switch
        m_relayRetired.insert(hConn);
        retiredSessions.push_back(sessionId);
    }

    for(auto const& sessionId : retiredSessions)
    {
        cDebug(
            "webrtc_signaling: session {} moved to a direct route, retiring "
            "the gateway relay",
            sessionId);
        nlohmann::json msg{
            {"type", "gns-connected"},
            {"sessionId", sessionId},
        };
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_outgoing.push_back(msg.dump());
        }
    }
}

void GatewayServerRegistration::ForgetConnection(HSteamNetConnection hConn)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_sessionIdByConnection.erase(hConn);
    m_directRouteTicks.erase(hConn);
    m_relayRetired.erase(hConn);
}

void GatewayServerRegistration::SendMetadata(std::string_view jsonPayload)
{
    if(!m_ws)
        return;
    nlohmann::json msg{
        {"type", "metadata"},
        {"data", std::string(jsonPayload)},
    };
    std::lock_guard<std::mutex> lock(m_mutex);
    m_outgoing.push_back(msg.dump());
}

} // namespace webrtc_signaling

#endif
