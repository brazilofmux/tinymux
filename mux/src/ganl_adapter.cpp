#include "autoconf.h"
#include "config.h"
#include "mux_format.h"
#include "ganl_adapter.h"
#include "modules.h"
#include "driverstate.h"
#include "driver_log.h"
#include "driver_bridge.h"
#include "interface.h"
#include "websocket.h"
#include "connection.h" // Include ConnectionBase definition
#include "network_types.h"

#include <chrono>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <limits>
#include <cerrno>

#ifdef UNIX_SSL
#include <openssl/ssl.h>
#endif

#if defined(_WIN32) || defined(WIN32)
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <arpa/inet.h>   // inet_pton
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#if defined(__linux__)
#include <dirent.h>      // count_open_fds() reads /proc/self/fd
#endif
#include <csignal>      // kill(), SIGKILL — bounded child reaping
#endif

#if defined(_WIN32)
static BOOL WINAPI ConsoleCtrlHandler(DWORD dwCtrlType)
{
    switch (dwCtrlType)
    {
    case CTRL_C_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_shutdown_flag = 1;
        return TRUE;
    default:
        return FALSE;
    }
}
#endif

static void close_fds_from(int firstFd, int maxfds)
{
#if defined(SYS_close_range)
    if (syscall(SYS_close_range, static_cast<unsigned int>(firstFd), ~0U, 0U) == 0)
    {
        return;
    }
#endif
    for (int i = firstFd; i < maxfds; ++i)
    {
        mux_close(i);
    }
}

extern const UTF8* disc_messages[];
extern const UTF8* disc_reasons[];
extern const UTF8* connect_fail;
void site_mon_send(const SOCKET port, const UTF8* address, DESC* d, const UTF8* msg);
namespace
{
    struct RemoteEndpoint
    {
        std::string host;
        uint16_t port{0};
    };

    RemoteEndpoint ParseRemoteAddress(const std::string& remoteAddress)
    {
        RemoteEndpoint endpoint;
        if (remoteAddress.empty())
        {
            return endpoint;
        }

        std::string hostPart = remoteAddress;
        std::string portPart;

        if (!remoteAddress.empty() && remoteAddress.front() == '[')
        {
            const auto closing = remoteAddress.find(']');
            if (closing != std::string::npos)
            {
                hostPart = remoteAddress.substr(1, closing - 1);
                const auto colon = remoteAddress.find(':', closing);
                if (colon != std::string::npos)
                {
                    portPart = remoteAddress.substr(colon + 1);
                }
            }
        }
        else
        {
            const auto colon = remoteAddress.rfind(':');
            if (colon != std::string::npos)
            {
                hostPart = remoteAddress.substr(0, colon);
                portPart = remoteAddress.substr(colon + 1);
            }
        }

        endpoint.host = hostPart;
        if (!portPart.empty())
        {
            char* endptr = nullptr;
            const unsigned long parsed = std::strtoul(portPart.c_str(), &endptr, 10);
            if (endptr != nullptr && *endptr == '\0' && parsed <= (std::numeric_limits<uint16_t>::max)())
            {
                endpoint.port = static_cast<uint16_t>(parsed);
            }
        }
        return endpoint;
    }

    bool PopulateDescriptorAddress(DESC* d, const RemoteEndpoint& endpoint)
    {
        if (!d || endpoint.host.empty())
        {
            return false;
        }

        UTF8 hostBuf[MBUF_SIZE];
        UTF8 portBuf[16];

        std::memset(hostBuf, 0, sizeof(hostBuf));
        std::memset(portBuf, 0, sizeof(portBuf));

        std::strncpy(reinterpret_cast<char*>(hostBuf), endpoint.host.c_str(), sizeof(hostBuf) - 1);
        if (endpoint.port != 0)
        {
            mux_sprintf(portBuf, sizeof(portBuf), T("%u"), endpoint.port);
        }

        MUX_ADDRINFO hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;

        MUX_ADDRINFO* res = nullptr;
        const UTF8* service = (endpoint.port != 0) ? portBuf : nullptr;
        const int status = mux_getaddrinfo(hostBuf, service, &hints, &res);
        if (status != 0 || res == nullptr || res->ai_addr == nullptr)
        {
            if (res != nullptr)
            {
                mux_freeaddrinfo(res);
            }
            return false;
        }

        const size_t addrLen = static_cast<size_t>(res->ai_addrlen);
        if (addrLen <= d->address.maxaddrlen())
        {
            std::memcpy(d->address.sa(), res->ai_addr, addrLen);
        }
        mux_freeaddrinfo(res);
        return true;
    }

    bool ApplyNetworkAddressToDesc(DESC* d, const ganl::NetworkAddress& netAddr)
    {
        if (!d || !netAddr.isValid())
        {
            return false;
        }

        const struct sockaddr* sa = netAddr.getSockAddr();
        const socklen_t len = netAddr.getSockAddrLen();
        if (len <= 0 || static_cast<size_t>(len) > d->address.maxaddrlen())
        {
            return false;
        }

        std::memcpy(d->address.sa(), sa, static_cast<size_t>(len));
        return true;
    }

    // Canonicalize an IPv4-mapped IPv6 address (::ffff:a.b.c.d) to its native
    // AF_INET form.  The GANL listeners are dual-stack (IPV6_V6ONLY=0), so an
    // inbound IPv4 connection is delivered as a sockaddr_in6 holding
    // ::ffff:a.b.c.d.  Left as-is, d->address stays AF_INET6 and an IPv4
    // `forbid a.b.c.d` rule (stored AF_INET) never matches it -- the ban is
    // bypassed simply by connecting IPv4 to the v6 socket (#800).  It also
    // makes the displayed/logged address the natural a.b.c.d rather than the
    // ::ffff: form.  Genuine IPv6 addresses are untouched.
    void CanonicalizeMappedV4(MUX_SOCKADDR& addr)
    {
#if defined(HAVE_SOCKADDR_IN6) && defined(HAVE_SOCKADDR_IN)
        if (AF_INET6 != addr.Family())
        {
            return;
        }
        const struct sockaddr_in6* sin6 =
            reinterpret_cast<const struct sockaddr_in6*>(addr.saro());
        if (nullptr == sin6 || !IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr))
        {
            return;
        }

        struct sockaddr_in sin;
        std::memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        // The embedded IPv4 is the trailing 4 bytes of the v4-mapped address.
        std::memcpy(&sin.sin_addr, sin6->sin6_addr.s6_addr + 12,
                    sizeof(sin.sin_addr));
        sin.sin_port = sin6->sin6_port;

        // Reassign from the fresh sockaddr_in (the ctor zero-inits its union),
        // so no stale sockaddr_in6 bytes linger behind the AF_INET form.
        addr = MUX_SOCKADDR(reinterpret_cast<const struct sockaddr*>(&sin));
#else
        UNUSED_PARAMETER(addr);
#endif
    }

    int MapGanlReasonToMux(ganl::DisconnectReason reason)
    {
        switch (reason)
        {
        case ganl::DisconnectReason::UserQuit:     return R_QUIT;
        case ganl::DisconnectReason::Timeout:      return R_TIMEOUT;
        case ganl::DisconnectReason::AdminKick:    return R_BOOT;
        case ganl::DisconnectReason::ServerShutdown:
            return R_GOING_DOWN;
        case ganl::DisconnectReason::LoginFailed:  return R_BADLOGIN;
        case ganl::DisconnectReason::GameFull:     return R_GAMEFULL;
        case ganl::DisconnectReason::TlsError:
        case ganl::DisconnectReason::NetworkError:
        case ganl::DisconnectReason::ProtocolError:
            return R_SOCKDIED;
        default:
            return R_UNKNOWN;
        }
    }

    int ClampMuxReason(int mux_reason)
    {
        if (mux_reason < R_MIN || mux_reason > R_MAX)
        {
            return R_UNKNOWN;
        }
        return mux_reason;
    }

    // #2193: the protocol-detect grace window, from the driver basket.
    //
    // This was a 500ms literal in two places -- the age-out sweep and the
    // main-loop timeout clamp -- with nothing tying them together, so they
    // could drift apart and the second one would silently stop bounding the
    // first.  One accessor now, one config value behind it.
    //
    // 0 means the window is disabled: `age >= 0` is true on the very first
    // sweep, and the clamp drives processEvents to a 0ms timeout, so the
    // connection is finalized in the same main-loop iteration it was
    // accepted in and the banner goes out at accept, as it does in 2.13.
    // Deliberately expressed as arithmetic rather than a second finalize
    // call site: the age-out path already carries the #2018 exception
    // barrier and the #1800 partial-preface replay, and a shortcut around
    // it would have to duplicate both.
    //
    CLinearTimeDelta ProtoDetectGrace()
    {
        int ms = g_dc.proto_detect_window;
        if (ms < 0)
        {
            ms = 0;
        }
        CLinearTimeDelta ltd;
        ltd.SetMilliseconds(static_cast<long>(ms));
        return ltd;
    }

    void InitializeTelnetOptions(DESC* d, bool connectionIsTls)
    {
        if (!d)
        {
            return;
        }

        enable_us(d, TELNET_EOR);
        enable_him(d, TELNET_EOR);
        enable_him(d, TELNET_SGA);
        enable_him(d, TELNET_TTYPE);
        enable_him(d, TELNET_NAWS);
        enable_him(d, TELNET_ENV);
//        enable_him(d, TELNET_OLDENV);
        enable_us(d, TELNET_CHARSET);
        enable_him(d, TELNET_CHARSET);
        enable_us(d, TELNET_MSSP);
        enable_us(d, TELNET_GMCP);
        // STARTTLS is not offered under GANL.  The in-band upgrade
        // path in process_input_helper() drives SSL_new/SSL_set_fd
        // directly on the socket fd, which conflicts with GANL's
        // network engine owning that fd.  Clients wanting TLS should
        // connect to the TLS listener port instead.
    }

    void FinalizeGanlConnection(GanlAdapter& adapter, DESC* d, bool connectionIsTls)
    {
        if (!d)
        {
            return;
        }

        InitializeTelnetOptions(d, connectionIsTls);

        UTF8* siteBuffer = alloc_mbuf("ganl_connection.address");
        if (siteBuffer != nullptr)
        {
            const struct sockaddr* sa = d->address.saro();
            if (sa != nullptr && sa->sa_family != 0)
            {
                d->address.ntop(siteBuffer, MBUF_SIZE);
            }
            else if (d->addr[0] != '\0')
            {
                std::strncpy(reinterpret_cast<char*>(siteBuffer), reinterpret_cast<const char*>(d->addr), MBUF_SIZE - 1);
                siteBuffer[MBUF_SIZE - 1] = '\0';
            }
            else
            {
                siteBuffer[0] = '\0';
            }

            site_mon_send(d->socket, siteBuffer, d, T("Connection"));
            free_mbuf(siteBuffer);
        }

        if (g_dc.use_hostname && d->addr[0] != '\0')
        {
            adapter.queue_dns_lookup(d->addr);
        }

        d->ss = SocketState::Accepted;
        welcome_user(d);

        // GANL READY — suppressed (redundant with NET/CONN log).
    }

    void HandleConnectedDescriptorPreAnnounce(DESC* d, int mux_reason, const CLinearTimeAbsolute& ltaNow)
    {
        if (!d || d->player == NOTHING)
        {
            return;
        }

        mux_reason = ClampMuxReason(mux_reason);

        atr_add_raw(d->player, A_REASON, disc_messages[mux_reason]);

        int64_t anFields[4] = {0, 0, 0, 0};
        fetch_ConnectionInfoFields(d->player, anFields);
        anFields[CIF_NUMCONNECTS]++;

        DESC* dOldest[2] = {nullptr, nullptr};
        find_oldest(d->player, dOldest);
        if (dOldest[0])
        {
            CLinearTimeDelta ltdFull = ltaNow - dOldest[0]->connected_at;
            const long tFull = ltdFull.ReturnSeconds();
            if (dOldest[0] == d)
            {
                CLinearTimeDelta ltdPart;
                if (dOldest[1])
                {
                    ltdPart = dOldest[1]->connected_at - dOldest[0]->connected_at;
                }
                else
                {
                    ltdPart = ltdFull;
                }
                const long tPart = ltdPart.ReturnSeconds();
                anFields[CIF_TOTALTIME] += tPart;
                if (anFields[CIF_LONGESTCONNECT] < tFull)
                {
                    anFields[CIF_LONGESTCONNECT] = tFull;
                }
            }
            anFields[CIF_LASTCONNECT] = tFull;
        }
        CLinearTimeAbsolute ltaLogout = ltaNow;
        put_ConnectionInfoFields(d->player, anFields, ltaLogout);

        if (mux_reason == R_LOGOUT)
        {
            STARTLOG(LOG_NET | LOG_LOGIN, "NET", "LOGO")
            UTF8* buff = alloc_mbuf("ganl_close.LOG.logout");
            mux_sprintf(buff, MBUF_SIZE, T("[%llu/%s] Logout by "), static_cast<unsigned long long>(d->socket), d->addr);
            g_pILog->log_text(buff);
            g_pILog->log_name(d->player);
            mux_sprintf(buff, MBUF_SIZE, T(" <Reason: %s>"), disc_reasons[mux_reason]);
            g_pILog->log_text(buff);
            free_mbuf(buff);
            ENDLOG;
        }
        else
        {
            STARTLOG(LOG_NET | LOG_LOGIN, "NET", "DISC")
            UTF8* buff = alloc_mbuf("ganl_close.LOG.disconn");
            mux_sprintf(buff, MBUF_SIZE, T("[%llu/%s] Logout by "), static_cast<unsigned long long>(d->socket), d->addr);
            g_pILog->log_text(buff);
            g_pILog->log_name(d->player);
            mux_sprintf(buff, MBUF_SIZE, T(" <Reason: %s>"), disc_reasons[mux_reason]);
            g_pILog->log_text(buff);
            free_mbuf(buff);
            ENDLOG;
            site_mon_send(d->socket, d->addr, d, T("Disconnection"));
        }

        STARTLOG(LOG_ACCOUNTING, "DIS", "ACCT");
        CLinearTimeDelta ltd = ltaNow - d->connected_at;
        const int Seconds = ltd.ReturnSeconds();
        UTF8* accnt = alloc_lbuf("ganl_close.LOG.accnt");
        const auto flags = drv_decode_flags(GOD, d->player);
        const auto locPlayer = drv_Location(d->player);
        const auto penPlayer = drv_Pennies(d->player);
        const auto PlayerName = drv_PureName(d->player);
        mux_sprintf(accnt, LBUF_SIZE, T("%d %s %d %d %d %d [%s] <%s> %s"),
            d->player, flags, d->command_count, Seconds, locPlayer, penPlayer,
            d->addr, disc_reasons[mux_reason], PlayerName);
        g_pILog->log_text(accnt);
        free_lbuf(accnt);
        free_sbuf(flags);
        ENDLOG;
    }

    void HandleUnconnectedDescriptorClose(DESC* d)
    {
        if (!d)
        {
            return;
        }

        STARTLOG(LOG_SECURITY | LOG_NET, "NET", "DISC");
        UTF8* buff = alloc_mbuf("ganl_close.LOG.neverconn");
        mux_sprintf(buff, MBUF_SIZE, T("[%llu/%s] Connection closed, never connected."),
            static_cast<unsigned long long>(d->socket), d->addr);
        g_pILog->log_text(buff);
        free_mbuf(buff);
        ENDLOG;
        site_mon_send(d->socket, d->addr, d, T("N/C Connection Closed"));
    }

    // Drop what is queued, and take the player off the descriptor.
    //
    void EndDescriptorSession(DESC* d)
    {
        process_output(d, false);
        clearstrings(d);

        if (d->flags & DS_CONNECTED)
        {
            d->flags &= ~DS_CONNECTED;
        }

        if (d->program_data != nullptr)
        {
            int num = 0;
            const auto range = g_dbref_to_descriptors_map.equal_range(d->player);
            for (auto it = range.first; it != range.second; ++it)
            {
                num++;
            }

            if (0 == num)
            {
                for (auto& wait_reg : d->program_data->wait_regs)
                {
                    if (wait_reg)
                    {
                        RegRelease(wait_reg);
                        wait_reg = nullptr;
                    }
                }
                NamedRegsClear(d->program_data->named_wait_regs);
                MEMFREE(d->program_data);
                atr_clr(d->player, A_PROGCMD);
            }
            d->program_data = nullptr;
        }

        if (d->player != NOTHING)
        {
            const dbref player = d->player;
            const auto range = g_dbref_to_descriptors_map.equal_range(player);
            for (auto it = range.first; it != range.second; ++it)
            {
                if (it->second == d)
                {
                    g_dbref_to_descriptors_map.erase(it);
                    break;
                }
            }
        }

        d->player = NOTHING;
    }

    void ResetDescriptorForLogout(DESC* d)
    {
        if (!d)
        {
            return;
        }

        // The client is the same.  Keep what is known about it, such as the size
        // of its window, and what it has sent after the LOGOUT.
        //
        EndDescriptorSession(d);

        d->connected_at.GetUTC();
        d->retries_left = g_dc.retry_limit;
        d->command_count = 0;
        d->timeout = g_dc.idle_timeout;
        d->username[0] = '\0';
        d->doing[0] = '\0';
        d->quota = g_dc.cmd_quota_max;
        d->last_time = d->connected_at;
        d->input_tot = d->input_size;
        d->output_tot = 0;
        d->encoding = d->negotiated_encoding;

        welcome_user(d);
    }
}

// --- GANL Callback Implementations ---

class GanlTinyMuxSessionManager : public ganl::SessionManager {
private:
    GanlAdapter& adapter_;

    // Parse a numeric IPv4/IPv6 address string into a MUX_SOCKADDR for the
    // address-check methods.  Returns false if the string is not a valid
    // numeric address.
    static bool ParseAddress(const std::string& address, MUX_SOCKADDR& out) {
        struct sockaddr_in sin;
        std::memset(&sin, 0, sizeof(sin));
        if (1 == inet_pton(AF_INET, address.c_str(), &sin.sin_addr)) {
            sin.sin_family = AF_INET;
            out = MUX_SOCKADDR(reinterpret_cast<const struct sockaddr*>(&sin));
            return true;
        }
        struct sockaddr_in6 sin6;
        std::memset(&sin6, 0, sizeof(sin6));
        if (1 == inet_pton(AF_INET6, address.c_str(), &sin6.sin6_addr)) {
            sin6.sin6_family = AF_INET6;
            out = MUX_SOCKADDR(reinterpret_cast<const struct sockaddr*>(&sin6));
            return true;
        }
        return false;
    }

public:
    GanlTinyMuxSessionManager(GanlAdapter& adapter) : adapter_(adapter) {}
    ~GanlTinyMuxSessionManager() override = default;

    bool initialize() override { return true; }
    void shutdown() override { }


    ganl::SessionId onConnectionOpen(ganl::ConnectionHandle handle, const std::string& remoteAddress) override {
        // During @restart, DESCs already exist — just wire up the mappings.
        if (adapter_.restarting_) {
            for (DESC* d : g_descriptors_list) {
                if (d && d->socket == static_cast<SOCKET>(handle)) {
                    std::shared_ptr<ganl::ConnectionBase> conn;
                    auto it = adapter_.handle_to_conn_.find(handle);
                    if (it != adapter_.handle_to_conn_.end()) {
                        conn = it->second;
                    }
                    adapter_.add_mapping(handle, d, conn);
                    return static_cast<ganl::SessionId>(handle);
                }
            }
            return ganl::InvalidSessionId;
        }

        GanlAdapter::ListenerContext listenerCtx{0, false};
        ganl::NetworkAddress remoteNetAddr;
        bool useTls = false;

        auto ctxIt = adapter_.connection_listener_map_.find(handle);
        if (ctxIt != adapter_.connection_listener_map_.end()) {
            listenerCtx = ctxIt->second;
            adapter_.connection_listener_map_.erase(ctxIt);
        }

        auto addrIt = adapter_.pending_remote_addresses_.find(handle);
        if (addrIt != adapter_.pending_remote_addresses_.end()) {
            remoteNetAddr = addrIt->second;
            adapter_.pending_remote_addresses_.erase(addrIt);
        }

        auto tlsIt = adapter_.pending_tls_flags_.find(handle);
        if (tlsIt != adapter_.pending_tls_flags_.end()) {
            useTls = tlsIt->second;
            adapter_.pending_tls_flags_.erase(tlsIt);
        }

        std::shared_ptr<ganl::ConnectionBase> conn;
        auto itConn = adapter_.handle_to_conn_.find(handle);
        if (itConn != adapter_.handle_to_conn_.end()) {
            conn = itConn->second;
        }
        if (!conn) {
            g_pILog->WriteString(tprintf(T("GANL: Missing ConnectionBase for handle %llu\n"),
                static_cast<unsigned long long>(handle)));
            return ganl::InvalidSessionId;
        }

        // d->socket (SOCKET) carries the connection handle for the @restart
        // re-wire (match above) and the get_desc/get_handle descriptor lookups.
        // On POSIX SOCKET is int, so a handle outside int range would truncate
        // and two handles differing only in their high bits would alias to the
        // same d->socket -- silently corrupting the descriptor map.  The POSIX
        // engines hand back small fds so this never happens today; guard it so
        // a future engine returning a wider (e.g. pointer-valued) handle fails
        // loudly here instead of aliasing (#790).
        if (handle > static_cast<ganl::ConnectionHandle>(
                         (std::numeric_limits<SOCKET>::max)())) {
            g_pILog->WriteString(tprintf(
                T("GANL: connection handle %llu exceeds SOCKET range; refusing.\n"),
                static_cast<unsigned long long>(handle)));
            conn->close(ganl::DisconnectReason::NetworkError);
            return ganl::InvalidSessionId;
        }

        DESC* d = adapter_.allocate_desc();
        if (!d) {
            g_pILog->WriteString(tprintf(T("GANL: Failed to allocate DESC for handle %llu\n"),
                static_cast<unsigned long long>(handle)));
            return ganl::InvalidSessionId;
        }

        d->socket = static_cast<SOCKET>(handle);
        d->flags = 0;
        d->connected_at.GetUTC();
        d->last_time = d->connected_at;
        d->retries_left = g_dc.retry_limit;
        d->command_count = 0;
        d->timeout = g_dc.idle_timeout;
        d->player = NOTHING;
        d->addr[0] = '\0';
        d->doing[0] = '\0';
        d->username[0] = '\0';
        d->output_prefix = nullptr;
        d->output_suffix = nullptr;
        d->output_size = 0;
        d->output_tot = 0;
        d->output_lost = 0;
        d->input_size = 0;
        d->input_tot = 0;
        d->input_lost = 0;
        d->input_throttled = false;
        d->raw_input_buf = nullptr;
        d->raw_input_at = nullptr;
        d->nOption = 0;
        d->raw_input_state = NVT_IS_NORMAL;
        d->raw_codepoint_state = CL_PRINT_START_STATE;
        d->raw_codepoint_length = 0;
        d->quota = g_dc.cmd_quota_max;
        d->program_data = nullptr;
        d->ws = nullptr;
        // #1800: pool-reused DESCs may retain a partial-preface length from
        // a prior connection that was freed mid-detection (sent "G"/"GE"/
        // "GET", then dropped).  Left stale, those 1-3 bytes are prepended
        // to this connection's input (cross-connection corruption / WS
        // misclassification), and a garbage-large value drives an OOB read
        // in the grace-timeout replay below.  Clear it like the other
        // residual-negotiation fields (#1126 pattern).
        //
        d->proto_detect_len = 0;
        d->ttype = nullptr;
        d->height = 24;
        d->width = 78;
        d->encoding = g_dc.default_charset;
        d->negotiated_encoding = g_dc.default_charset;
        // #1126: pool-reused DESCs may retain residual negotiation flags.
        //
        d->gmcp_enabled = false;
        d->charset_request_pending = false;
        d->sbOverflow = false;              // #1131
        d->connlog_id = 0;                  // #1126: parity with restart path

        for (auto& state : d->nvt_him_state) {
            state = OPTION_NO;
        }
        for (auto& state : d->nvt_us_state) {
            state = OPTION_NO;
        }

        const RemoteEndpoint endpoint = ParseRemoteAddress(remoteAddress);
        bool haveSockAddr = ApplyNetworkAddressToDesc(d, remoteNetAddr);
        if (!haveSockAddr && !endpoint.host.empty()) {
            haveSockAddr = PopulateDescriptorAddress(d, endpoint);
        }
        if (!haveSockAddr) {
            // #1135: fail closed — without a peer sockaddr, site ACL and
            // per-source rate/preauth defenses cannot run.
            //
            // Damp like other refusal paths (refusal_log_wanted) so an
            // RST-race flood cannot amplify into unbounded log spam.
            //
            const UTF8 *addrLabel = d->addr[0] != '\0' ? d->addr
                : (!remoteAddress.empty()
                    ? reinterpret_cast<const UTF8 *>(remoteAddress.c_str())
                    : T("UNKNOWN"));
            if (refusal_log_wanted(addrLabel))
            {
                STARTLOG(LOG_NET | LOG_SECURITY, "NET", "SITE");
                UTF8 *logBuf = alloc_mbuf("ganl_connection.LOG.noaddr");
                mux_sprintf(logBuf, MBUF_SIZE,
                    T("[%llu/%s] Connection refused: peer address unavailable."),
                    static_cast<unsigned long long>(handle), addrLabel);
                g_pILog->log_text(logBuf);
                free_mbuf(logBuf);
                ENDLOG;
            }
            adapter_.free_desc2(d);
            return ganl::InvalidSessionId;
        }

        // Normalize an IPv4-mapped IPv6 source to native AF_INET before the
        // address is used for access control (isForbid below), display, or
        // logging (#800).  Covers both the GANL sockaddr and the parsed-host
        // fallback above.
        if (haveSockAddr) {
            CanonicalizeMappedV4(d->address);
        }

        if (haveSockAddr) {
            d->address.ntop(d->addr, sizeof(d->addr));
        } else if (!endpoint.host.empty()) {
            std::strncpy(reinterpret_cast<char*>(d->addr), endpoint.host.c_str(), sizeof(d->addr) - 1);
            d->addr[sizeof(d->addr) - 1] = '\0';
        } else if (!remoteAddress.empty()) {
            std::strncpy(reinterpret_cast<char*>(d->addr), remoteAddress.c_str(), sizeof(d->addr) - 1);
            d->addr[sizeof(d->addr) - 1] = '\0';
        }

        UTF8 addrText[MBUF_SIZE];
        addrText[0] = '\0';
        if (haveSockAddr) {
            d->address.ntop(addrText, MBUF_SIZE);
        } else if (d->addr[0] != '\0') {
            std::strncpy(reinterpret_cast<char*>(addrText), reinterpret_cast<const char*>(d->addr), MBUF_SIZE - 1);
            addrText[MBUF_SIZE - 1] = '\0';
        }

        if (haveSockAddr && g_access_list.isForbid(&d->address)) {
            // One damping decision drives both the log line and the staff
            // broadcast — same nospam_connect path as rate/preauth refusals.
            // A flood against a known-forbidden site (or a large Tor include
            // list) must not turn into disk/output amplification.
            //
            const bool bTell = refusal_log_wanted(
                addrText[0] != '\0' ? addrText : T("UNKNOWN"));
            if (bTell)
            {
                STARTLOG(LOG_NET | LOG_SECURITY, "NET", "SITE");
                UTF8* logBuf = alloc_mbuf("ganl_connection.LOG.badsite");
                mux_sprintf(logBuf, MBUF_SIZE, T("[%llu/%s] Connection refused.  (Remote port %d)"),
                    static_cast<unsigned long long>(d->socket), addrText[0] != '\0' ? addrText : T("UNKNOWN"), d->address.port());
                g_pILog->log_text(logBuf);
                free_mbuf(logBuf);
                ENDLOG;

                UTF8* siteBuffer = alloc_mbuf("ganl_connection.address");
                if (siteBuffer != nullptr)
                {
                    d->address.ntop(siteBuffer, MBUF_SIZE);
                    // #1133: pass DESC so HI_NOSITEMON / SUSPECT apply.
                    //
                    site_mon_send(d->socket, siteBuffer, d, T("Connection refused"));
                    free_mbuf(siteBuffer);
                }
            }
            fcache_rawdump(static_cast<SOCKET>(d->socket), FC_CONN_SITE);

            adapter_.free_desc2(d);
            return ganl::InvalidSessionId;
        }

        // Connection-rate limit (per source address).
        //
        // Checked BEFORE the pre-auth cap because it is the cheaper test and
        // catches the case the pre-auth cap structurally cannot: an attacker
        // who connects and immediately disconnects never accumulates
        // concurrent sockets, and never attempts a login, so neither
        // max_preauth_sitecons nor login_fail_limit ever sees them -- while
        // every cycle still costs an accept, a DESC, the welcome file dump,
        // the site checks and a log line.
        //
        // The refusal is transient by design.  Rhost answers this with an
        // automatic register/forbid sitelock; on a shared address that is the
        // wrong answer, because one abuser in a dorm would lock out the whole
        // building until an admin undid it by hand.  A refusal that heals as
        // the bucket refills costs a legitimate player seconds instead.
        //
        if (haveSockAddr)
        {
            int nWait = 0;
            if (connect_rate_exceeded(d->address, &nWait))
            {
                // One damping decision drives BOTH the log line and the staff
                // broadcast.  refusal_log_wanted() advances the run counter,
                // so it must be called exactly once per refusal; and the
                // broadcast needs the damping at least as much as the log
                // does -- telling every watching wizard about every refused
                // connection turns a connection flood into an output flood,
                // with work proportional to refusals x staff online.
                //
                const bool bTell = refusal_log_wanted(
                    addrText[0] != '\0' ? addrText : T("UNKNOWN"));
                if (bTell)
                {
                    STARTLOG(LOG_NET | LOG_SECURITY, "NET", "RATE");
                    UTF8 *logBuf = alloc_mbuf("ganl_connection.LOG.rate");
                    mux_sprintf(logBuf, MBUF_SIZE,
                        T("[%llu/%s] Refused: connection rate exceeded "
                          "(max_lastsite_cnt %d per %ds); %ds remaining."),
                        static_cast<unsigned long long>(d->socket),
                        addrText[0] != '\0' ? addrText : T("UNKNOWN"),
                        g_dc.max_lastsite_cnt, g_dc.min_con_attempt, nWait);
                    g_pILog->log_text(logBuf);
                    free_mbuf(logBuf);
                    ENDLOG;

                    // Tell the humans too, naming the action taken -- staff
                    // watching SiteMon already see forbid_site refusals, and
                    // were blind to this one.
                    //
                    UTF8 *siteBuf = alloc_mbuf("ganl_connection.SITEMON.rate");
                    d->address.ntop(siteBuf, MBUF_SIZE);
                    // #1133: pass DESC so HI_NOSITEMON / SUSPECT apply.
                    //
                    site_mon_send(d->socket, siteBuf, d,
                        T("Connection refused [rate limit]"));
                    free_mbuf(siteBuf);
                }

                // Raw write: the DESC is torn down immediately below, so the
                // normal output queue would never be flushed.
                //
                {
                    static const char sMsg[] =
                        "Too many connections from your address.  Please wait "
                        "a moment and try again.\r\n";
                    const char *pMsg = sMsg;
                    int nRemaining = static_cast<int>(sizeof(sMsg) - 1);
                    while (0 < nRemaining)
                    {
                        int cnt = SOCKET_WRITE(d->socket, pMsg, nRemaining, 0);
                        if (cnt < 0)
                        {
                            break;
                        }
                        nRemaining -= cnt;
                        pMsg += cnt;
                    }
                }

                adapter_.free_desc2(d);
                return ganl::InvalidSessionId;
            }
        }

        // Pre-authentication connection cap (per source key).
        //
        // Slowloris / descriptor-exhaustion holds many half-open sockets that
        // never log in.  Legitimate multi-connection use is normal in MUSH —
        // a dorm or NAT puts many players behind one address, households
        // share one, and a single player commonly sits on several alts — but
        // all of that AUTHENTICATES promptly, so it does not accumulate
        // pre-auth sockets.  Counting only NOT-YET-AUTHENTICATED connections
        // therefore bounds the anonymous front door without ever limiting
        // real play.  Refusal is transient and self-healing: a slot frees the
        // moment a peer authenticates or conn_timeout reaps it, so a rare
        // collision costs a retry, not a lockout.
        //
        // Grouping uses same_source_key() (IPv4 host / IPv6 /64), matching the
        // login-fail and connect-rate defenses.  same_address() would let one
        // IPv6 customer open max_preauth_sitecons sockets per address across
        // the whole /64 and exhaust the fd table without tripping the cap.
        //
        if (  0 < g_dc.max_preauth_sitecons
           && haveSockAddr)
        {
            int nPreauth = 0;
            for (DESC *dOther : g_descriptors_list)
            {
                if (  nullptr != dOther
                   && 0 == (dOther->flags & DS_CONNECTED)
                   && dOther->address.same_source_key(d->address))
                {
                    nPreauth++;
                }
            }

            if (g_dc.max_preauth_sitecons <= nPreauth)
            {
                const bool bTell = refusal_log_wanted(
                    addrText[0] != '\0' ? addrText : T("UNKNOWN"));
                if (bTell)
                {
                    STARTLOG(LOG_NET | LOG_SECURITY, "NET", "SITE");
                    UTF8 *logBuf = alloc_mbuf("ganl_connection.LOG.preauth");
                    mux_sprintf(logBuf, MBUF_SIZE,
                        T("[%llu/%s] Refused: %d unauthenticated connections already "
                          "pending from this address (max_preauth_sitecons %d)."),
                        static_cast<unsigned long long>(d->socket),
                        addrText[0] != '\0' ? addrText : T("UNKNOWN"),
                        nPreauth, g_dc.max_preauth_sitecons);
                    g_pILog->log_text(logBuf);
                    free_mbuf(logBuf);
                    ENDLOG;

                    UTF8 *siteBuf = alloc_mbuf("ganl_connection.SITEMON.preauth");
                    d->address.ntop(siteBuf, MBUF_SIZE);
                    // #1133: pass DESC so HI_NOSITEMON / SUSPECT apply.
                    //
                    site_mon_send(d->socket, siteBuf, d,
                        T("Connection refused [pre-auth limit]"));
                    free_mbuf(siteBuf);
                }

                // Tell the peer why, so a legitimate player knows to retry
                // rather than seeing a bare dropped connection.  Written raw
                // (as fcache_rawdump does): the DESC is torn down immediately
                // below, so the normal output queue would never be flushed.
                {
                    static const char sMsg[] =
                        "Too many connections from your address are waiting to "
                        "log in.  Please try again in a moment.\r\n";
                    const char *pMsg = sMsg;
                    int nRemaining = static_cast<int>(sizeof(sMsg) - 1);
                    while (0 < nRemaining)
                    {
                        int cnt = SOCKET_WRITE(d->socket, pMsg, nRemaining, 0);
                        if (cnt < 0)
                        {
                            break;
                        }
                        nRemaining -= cnt;
                        pMsg += cnt;
                    }
                }

                adapter_.free_desc2(d);
                return ganl::InvalidSessionId;
            }
        }

        // Charge only connections we actually accept.  Rate and pre-auth
        // refusals above return without reaching here.  Charging a refused
        // attempt would hold a shared address at zero for as long as one
        // attacker kept trying, starving legitimate users of the refill.
        //
        if (haveSockAddr)
        {
            connect_rate_charge(d->address);
        }

        auto listIt = g_descriptors_list.insert(g_descriptors_list.begin(), d);
        g_descriptors_map.insert(std::make_pair(d, listIt));

#ifdef UNIX_SSL
        d->ss = useTls ? SocketState::SSLAcceptAgain : SocketState::Accepted;
#else
        d->ss = SocketState::Accepted;
#endif

        adapter_.add_mapping(handle, d, conn);

        const unsigned short resolvedPort = haveSockAddr ? d->address.port() : endpoint.port;

        STARTLOG(LOG_NET | LOG_LOGIN, "NET", "CONN");
        g_pILog->WriteString(tprintf(T("[%d/%s] Connection opened (remote port %u)"),
            d->socket,
            addrText[0] != '\0' ? addrText : T("UNKNOWN"),
            static_cast<unsigned int>(resolvedPort)));
        ENDLOG;

        // GANL ACPT — suppressed (redundant with NET/CONN log).

        if (useTls) {
            // For TLS connections, defer finalization until the TLS handshake
            // completes and the GANL connection reaches Running state.
            // Sending welcome text before TLS is established causes it to
            // buffer in applicationOutput_ and never get flushed.
            adapter_.pending_finalizations_.push_back({handle, true});
        } else {
            // Defer finalization until first data arrives so we can
            // distinguish telnet from WebSocket before sending telnet
            // negotiation bytes (which would corrupt a WS handshake).
            // last_time marks the start of the proto-detect window (#1074);
            // process_tinyMUX_tasks ages it out if the client never speaks.
            //
            d->flags |= DS_NEED_PROTO;
            d->last_time.GetUTC();
        }

        return static_cast<ganl::SessionId>(handle);
    }

    void onDataReceived(ganl::SessionId sessionId, const std::string& data) override {
        ganl::ConnectionHandle handle = static_cast<ganl::ConnectionHandle>(sessionId);
        DESC* d = adapter_.get_desc(handle);
        if (!d) {
            return;
        }

        // GANL RECV — suppressed (per-packet noise).

        // Undo autodark
        //
        if (d->flags & DS_AUTODARK)
        {
            // Clear the DS_AUTODARK on every related session.
            //
            const auto range = g_dbref_to_descriptors_map.equal_range(d->player);
            for (auto it = range.first; it != range.second; ++it)
            {
                DESC* d1 = it->second;
                d1->flags &= ~DS_AUTODARK;
            }
            drv_s_Flags(d->player, FLAG_WORD1, drv_Flags(d->player, FLAG_WORD1) & ~DARK);
        }

        // WebSocket: if handshake is in progress, continue it.
        //
        // Clear the handshake flag BEFORE the call: on completion,
        // ws_process_handshake feeds any trailing bytes to the frame
        // parser, which can fail the connection and free d
        // synchronously, so d must not be touched after a true
        // return.  A false return means the handshake needs more
        // header bytes and cannot have closed the connection —
        // restoring the flag is safe.
        //
        if (d->flags & DS_WEBSOCKET_HS)
        {
            d->flags &= ~DS_WEBSOCKET_HS;
            if (!ws_process_handshake(d, data.data(), data.size()))
            {
                d->flags |= DS_WEBSOCKET_HS;
            }
            return;
        }

        // WebSocket: if upgraded, decode frames.
        //
        if (d->flags & DS_WEBSOCKET)
        {
            ws_process_input(d, data.data(), data.size());
            return;
        }

        // Protocol detection.  We deferred telnet initialization so IAC
        // bytes don't corrupt a potential WebSocket HTTP upgrade (ws://
        // or wss://).  TCP may split the "GET " preface across reads
        // (#1800): keep DS_NEED_PROTO while the accumulated bytes are a
        // proper prefix of "GET ", then classify once decided.
        //
        if (d->flags & DS_NEED_PROTO)
        {
            const bool isTls = (d->flags & DS_TLS) != 0;
            static const char kGetPref[] = "GET ";

            // Accumulate prior partial preface + this read.
            //
            std::string acc;
            acc.reserve(d->proto_detect_len + data.size());
            if (0 < d->proto_detect_len)
            {
                acc.append(d->proto_detect_buf, d->proto_detect_len);
            }
            acc.append(data);

            bool matchesPrefix = true;
            const size_t nCheck = (acc.size() < 4) ? acc.size() : 4;
            for (size_t i = 0; i < nCheck; ++i)
            {
                if (acc[i] != kGetPref[i])
                {
                    matchesPrefix = false;
                    break;
                }
            }

            if (matchesPrefix && acc.size() < 4)
            {
                // Still ambiguous ("G" / "GE" / "GET") — wait for more
                // bytes or the #1074 grace timeout.
                //
                d->proto_detect_len = acc.size();
                memcpy(d->proto_detect_buf, acc.data(), d->proto_detect_len);
                return;
            }

            d->flags &= ~DS_NEED_PROTO;
            d->proto_detect_len = 0;

            if (matchesPrefix)
            {
                d->ws = new ws_state();
                if (!ws_process_handshake(d, acc.data(), acc.size()))
                {
                    d->flags |= DS_WEBSOCKET_HS;
                }
                return;
            }

            // Not WebSocket — finalize as telnet and replay every byte
            // (including any previously buffered prefix).
            //
            FinalizeGanlConnection(adapter_, d, isTls);
            process_input_helper(d, const_cast<char*>(acc.data()),
                                 static_cast<int>(acc.size()));
            return;
        }

        // Feed raw bytes through TinyMUX's existing NVT parser.
        // process_input_helper handles all telnet negotiation, charset
        // detection, and command queuing.
        process_input_helper(d, const_cast<char*>(data.data()),
                             static_cast<int>(data.size()));
    }

    // The last output is still on its way, but the session ends now: nothing
    // more runs, and the player is not connected any more.  Only the DESC stays,
    // because a caller may still be using it; onConnectionClose() frees it.
    //
    void onConnectionClosing(ganl::SessionId sessionId, ganl::DisconnectReason reason) override {
        DESC* d = adapter_.get_desc(static_cast<ganl::ConnectionHandle>(sessionId));
        if (  !d
           || (d->flags & DS_CLOSING)) {
            return;
        }
        d->flags |= DS_CLOSING;

        CLinearTimeAbsolute ltaNow;
        ltaNow.GetUTC();
        const int clamped_reason = ClampMuxReason(MapGanlReasonToMux(reason));
        if (d->player != NOTHING) {
            HandleConnectedDescriptorPreAnnounce(d, clamped_reason, ltaNow);
            announce_disconnect(d->player, d, disc_messages[clamped_reason]);
        }
        else {
            HandleUnconnectedDescriptorClose(d);
        }
        EndDescriptorSession(d);
        freeqs(d);
        drv_CancelTask(Task_ProcessCommand, d, 0);

        const auto it = g_descriptors_map.find(d);
        if (it != g_descriptors_map.end()) {
            g_descriptors_list.erase(it->second);
            g_descriptors_map.erase(it);
        }
    }

    void onConnectionClose(ganl::SessionId sessionId, ganl::DisconnectReason reason) override {
        ganl::ConnectionHandle handle = static_cast<ganl::ConnectionHandle>(sessionId);
        adapter_.connections_closed_++;
        DESC* d = adapter_.get_desc(handle);
        if (!d) {
            return;
        }

        // GANL CLOSE — suppressed (redundant with NET/DISC or NET/LOGO).

        const CLinearTimeAbsolute ltaNow = [&]() {
            CLinearTimeAbsolute tmp; tmp.GetUTC(); return tmp;
        }();

        const int mux_reason = MapGanlReasonToMux(reason);
        const int clamped_reason = ClampMuxReason(mux_reason);

        if (clamped_reason == R_LOGOUT)
        {
            if (d->player != NOTHING)
            {
                HandleConnectedDescriptorPreAnnounce(d, clamped_reason, ltaNow);
                announce_disconnect(d->player, d, disc_messages[clamped_reason]);
            }
            else
            {
                HandleUnconnectedDescriptorClose(d);
            }

            ResetDescriptorForLogout(d);
            return;
        }

        if (d->flags & DS_CLOSING) {
            // onConnectionClosing() has done this.
        }
        else if (d->player != NOTHING) {
            HandleConnectedDescriptorPreAnnounce(d, clamped_reason, ltaNow);
            announce_disconnect(d->player, d, disc_messages[clamped_reason]);
        }
        else {
            HandleUnconnectedDescriptorClose(d);
        }

        // Cleanup TinyMUX resources associated with the DESC.
        //
        // Flush any final queued output to the socket — but only if the
        // connection is still live.  This used to be gated on
        // `reason != ServerShutdown`, inferring destructor-driven teardown
        // from the disconnect reason (#802).  That is fragile: ~ConnectionBase
        // can reach cleanupResources with any reason.  Gate on actual state
        // instead.  During teardown the connection's shared_ptr has already
        // been released from handle_to_conn_ (that release is what dropped the
        // refcount to zero and ran ~ConnectionBase), so get_connection()
        // returns null; and even if a future ownership change kept it
        // reachable, isTearingDown() catches it.  Either way we must not
        // synthesize a send into a half-destroyed object (re-entrant
        // destructor / pure-virtual call).
        std::shared_ptr<ganl::ConnectionBase> conn = adapter_.get_connection(d);
        if (conn && !conn->isTearingDown()) {
            process_output(d, false);
        }
        clearstrings(d);
        freeqs(d);

        // Free WebSocket state if allocated.
        //
        if (d->ws)
        {
            delete d->ws;
            d->ws = nullptr;
        }

        if (d->flags & DS_CONNECTED)
        {
            d->flags &= ~DS_CONNECTED;
        }

        if (d->program_data != nullptr)
        {
            int num = 0;
            const auto range = g_dbref_to_descriptors_map.equal_range(d->player);
            for (auto it = range.first; it != range.second; ++it)
            {
                num++;
            }

            if (num == 0)
            {
                for (auto& wait_reg : d->program_data->wait_regs)
                {
                    if (wait_reg)
                    {
                        RegRelease(wait_reg);
                        wait_reg = nullptr;
                    }
                }
                NamedRegsClear(d->program_data->named_wait_regs);
                MEMFREE(d->program_data);
                atr_clr(d->player, A_PROGCMD);
            }
            d->program_data = nullptr;
        }

        drv_CancelTask(Task_ProcessCommand, d, 0);

        if (d->player != NOTHING)
        {
            const dbref player = d->player;
            const auto range = g_dbref_to_descriptors_map.equal_range(player);
            for (auto itPlayer = range.first; itPlayer != range.second; ++itPlayer)
            {
                if (itPlayer->second == d)
                {
                    g_dbref_to_descriptors_map.erase(itPlayer);
                    break;
                }
            }
        }

        auto mapIt = g_descriptors_map.find(d);
        if (mapIt != g_descriptors_map.end()) {
            g_descriptors_list.erase(mapIt->second);
            g_descriptors_map.erase(mapIt);
        }

        // Remove mapping FIRST
        adapter_.remove_mapping(d);

        // Free queues, then destroy non-trivial members, then free the DESC.
        freeqs(d);
        adapter_.free_desc2(d);

    }

    bool sendToSession(ganl::SessionId sessionId, const std::string& message) override {
        ganl::ConnectionHandle handle = static_cast<ganl::ConnectionHandle>(sessionId);
        DESC* d = adapter_.get_desc(handle);
        if (!d) return false;

        // Directly send using adapter's send_data
        adapter_.send_data(d, message.c_str(), message.length());
        return true;
    }

    bool broadcastMessage(const std::string& message, ganl::SessionId except = ganl::InvalidSessionId) override {
        if (message.empty()) {
            return true;
        }

        const ganl::ConnectionHandle exceptHandle = (except != ganl::InvalidSessionId)
            ? static_cast<ganl::ConnectionHandle>(except)
            : ganl::InvalidConnectionHandle;

        bool sentAny = false;
        for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it) {
            DESC* target = *it;
            if (!target) {
                continue;
            }

            const ganl::ConnectionHandle handle = adapter_.get_handle(target);
            if (exceptHandle != ganl::InvalidConnectionHandle && handle == exceptHandle) {
                continue;
            }

            adapter_.send_data(target, message.c_str(), message.size());
            sentAny = true;
        }
        return sentAny;
    }

    bool disconnectSession(ganl::SessionId sessionId, ganl::DisconnectReason reason) override {
        ganl::ConnectionHandle handle = static_cast<ganl::ConnectionHandle>(sessionId);
        DESC* d = adapter_.get_desc(handle);
        if (!d) return false;

        adapter_.close_connection(d, reason);
        return true;
    }

    bool authenticateSession(ganl::SessionId sessionId, ganl::ConnectionHandle connHandle,
        const std::string& username, const std::string& password) override {
        UNUSED_PARAMETER(sessionId);

        DESC* d = adapter_.get_desc(connHandle);
        if (!d) {
            return false;
        }

        UTF8* user = alloc_lbuf("ganl_auth.user");
        UTF8* pass = alloc_lbuf("ganl_auth.pass");
        if (!user || !pass) {
            if (user) {
                free_lbuf(user);
            }
            if (pass) {
                free_lbuf(pass);
            }
            return false;
        }

        mux_strncpy(user, reinterpret_cast<const UTF8*>(username.c_str()), LBUF_SIZE - 1);
        mux_strncpy(pass, reinterpret_cast<const UTF8*>(password.c_str()), LBUF_SIZE - 1);

        auto cleanupBuffers = [&]() {
            if (user) {
                free_lbuf(user);
                user = nullptr;
            }
            if (pass) {
                free_lbuf(pass);
                pass = nullptr;
            }
        };

        auto logReject = [&](const UTF8* logcode, const UTF8* logtype, const UTF8* logreason, dbref playerRef) {
            STARTLOG(LOG_LOGIN | LOG_SECURITY, logcode, T("RJCT"));
            UTF8* buff = alloc_mbuf("ganl_auth.reject");
            mux_sprintf(buff, MBUF_SIZE, T("[%llu/%s] %s rejected to "), static_cast<unsigned long long>(d->socket), d->addr, logtype);
            g_pILog->log_text(buff);
            free_mbuf(buff);
            if (playerRef != NOTHING) {
                g_pILog->log_name(playerRef);
            } else {
                g_pILog->log_text(user);
            }
            g_pILog->log_text(T(" ("));
            g_pILog->log_text(logreason);
            g_pILog->log_text(T(")"));
            ENDLOG;
        };

        auto rejectWithMessage = [&](const UTF8* logcode, const UTF8* logtype, const UTF8* logreason,
                                     dbref playerRef, int filecache, const UTF8* motd,
                                     ganl::DisconnectReason reason) {
            logReject(logcode, logtype, logreason, playerRef);
            fcache_dump(d, filecache);
            if (motd && *motd) {
                queue_string(d, motd);
                queue_write_LEN(d, T("\r\n"), 2);
            }
            cleanupBuffers();
            adapter_.close_connection(d, reason);
            return false;
        };

        const int hostInfo = g_access_list.check(&d->address);

        bool isGuestConnect = false;

        if (string_prefix(user, g_dc.guest_prefix)) {
            if (hostInfo & HI_NOGUEST) {
                return rejectWithMessage(T("CONN"), T("Connect"), T("Guest Site Forbidden"), NOTHING,
                    FC_CONN_REG, g_dc.downmotd_msg, ganl::DisconnectReason::ServerShutdown);
            }

            if (g_dc.control_flags & CF_LOGIN) {
                if (g_dc.number_guests <= 0 || !drv_Good_obj(g_dc.guest_char) || !(g_dc.control_flags & CF_GUEST)) {
                    queue_write(d, T("Guest logins are disabled.\r\n"));
                    cleanupBuffers();
                    return false;
                }

                const UTF8* guestUser = drv_CreateGuest(d);
                if (!guestUser) {
                    cleanupBuffers();
                    return false;
                }

                mux_strncpy(user, guestUser, LBUF_SIZE - 1);
                mux_strncpy(pass, reinterpret_cast<const UTF8*>(GUEST_PASSWORD), LBUF_SIZE - 1);
                isGuestConnect = true;
            }
        }

        int nplayers;
        if (g_dc.max_players < 0) {
            nplayers = g_dc.max_players - 1;
        } else {
            nplayers = 0;
            for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it) {
                DESC* d2 = *it;
                if (d2->flags & DS_CONNECTED) {
                    nplayers++;
                }
            }
        }

        UTF8 hostAddress[MBUF_SIZE];
        hostAddress[0] = '\0';
        const struct sockaddr* sa = d->address.saro();
        if (sa != nullptr && sa->sa_family != 0) {
            d->address.ntop(hostAddress, sizeof(hostAddress));
        } else if (d->addr[0] != '\0') {
            mux_strncpy(hostAddress, reinterpret_cast<const UTF8*>(d->addr), sizeof(hostAddress) - 1);
        } else {
            std::string remote = adapter_.get_engine()->getRemoteAddress(connHandle);
            mux_strncpy(hostAddress, reinterpret_cast<const UTF8*>(remote.c_str()), sizeof(hostAddress) - 1);
        }

        dbref player = NOTHING;
        g_pIPlayerSession->ConnectPlayer(user, pass, d->addr, d->username, hostAddress, &player);
        if (player == NOTHING || (!isGuestConnect && drv_CheckGuest(player))) {
            queue_write(d, connect_fail);
            STARTLOG(LOG_LOGIN | LOG_SECURITY, "CON", "BAD");
            UTF8* buff = alloc_lbuf("ganl_auth.badconnect");
            mux_sprintf(buff, LBUF_SIZE, T("[%llu/%s] Failed connect to ‘%s’"), static_cast<unsigned long long>(d->socket), d->addr, user);
            g_pILog->log_text(buff);
            free_lbuf(buff);
            ENDLOG;

            if (--(d->retries_left) <= 0) {
                cleanupBuffers();
                adapter_.close_connection(d, ganl::DisconnectReason::LoginFailed);
            } else {
                cleanupBuffers();
            }
            return false;
        }

        const bool loginsEnabled = (g_dc.control_flags & CF_LOGIN) != 0;
        const bool belowCap = (g_dc.max_players < 0) || (nplayers < g_dc.max_players);
        const bool privileged = drv_WizRoy(player) || God(player);

        if (!( (loginsEnabled && belowCap) || privileged )) {
            if (!loginsEnabled) {
                return rejectWithMessage(T("CON"), T("Connect"), T("Logins Disabled"), player,
                    FC_CONN_DOWN, g_dc.downmotd_msg, ganl::DisconnectReason::ServerShutdown);
            }
            return rejectWithMessage(T("CON"), T("Connect"), T("Game Full"), player,
                FC_CONN_FULL, g_dc.fullmotd_msg, ganl::DisconnectReason::GameFull);
        }

        if ((drv_Powers(player) & POW_GUEST) && (hostInfo & HI_NOGUEST)) {
            return rejectWithMessage(T("CON"), T("Connect"), T("Guest Site Forbidden"), player,
                FC_CONN_SITE, g_dc.downmotd_msg, ganl::DisconnectReason::ServerShutdown);
        }

        STARTLOG(LOG_LOGIN, "CON", "LOGIN");
        UTF8* loginBuff = alloc_mbuf("ganl_auth.login");
        mux_sprintf(loginBuff, MBUF_SIZE, T("[%llu/%s] Connected to "), static_cast<unsigned long long>(d->socket), d->addr);
        g_pILog->log_text(loginBuff);
        g_pILog->log_name_and_loc(player);
        free_mbuf(loginBuff);
        ENDLOG;

        d->flags |= DS_CONNECTED;
        d->connected_at.GetUTC();
        d->player = player;

        const auto range = g_dbref_to_descriptors_map.equal_range(player);
        for (auto it = range.first; it != range.second; ++it) {
            DESC* d2 = it->second;
            if (d2->program_data != nullptr && d->program_data == nullptr) {
                d->program_data = d2->program_data;
            } else if (d2->program_data != nullptr) {
                mux_assert(d->program_data == d2->program_data);
            }
        }

        ganl_associate_player(d, player);

        {
            desc_addhash(d);
            int numConnections = count_player_descs(player);
            bool isPueblo = (d->flags & DS_PUEBLOCLIENT) != 0;
            bool isSusp = g_access_list.isSuspect(&d->address);
            int timeout = g_dc.idle_timeout;
            g_pIPlayerSession->AnnounceConnect(player, numConnections,
                isPueblo, isSusp, d->addr, d->username, hostAddress,
                &timeout, &d->connlog_id);
            d->timeout = timeout;
        }

        if (nullptr != d->program_data) {
            queue_write_LEN(d, T(">\377\371"), 3);
        }

        cleanupBuffers();
        return true;
    }

    void onAuthenticationSuccess(ganl::SessionId sessionId, int playerId) {
        // This might be redundant if authenticateSession handles everything.
        // Could be used for post-authentication setup if needed.
    }

    int getPlayerId(ganl::SessionId sessionId) override {
        DESC* d = adapter_.get_desc(static_cast<ganl::ConnectionHandle>(sessionId));
        return (d && d->player != NOTHING) ? d->player : -1;
    }

    ganl::SessionState getSessionState(ganl::SessionId sessionId) override {
        DESC* d = adapter_.get_desc(static_cast<ganl::ConnectionHandle>(sessionId));
        if (!d) return ganl::SessionState::Closed;
        if (d->player == NOTHING) return ganl::SessionState::Authenticating; // Or Connecting?
        return ganl::SessionState::Connected;
    }

    ganl::SessionStats getSessionStats(ganl::SessionId sessionId) override {
        DESC* d = adapter_.get_desc(static_cast<ganl::ConnectionHandle>(sessionId));
        ganl::SessionStats stats = {};
        if (d) {
            // Approximate mapping
            stats.bytesReceived = d->input_tot;
            stats.bytesSent = d->output_tot;
            stats.commandsProcessed = d->command_count;
            stats.connectedAt = d->connected_at.ReturnSeconds();
            stats.lastActivity = d->last_time.ReturnSeconds();
        }
        return stats;
    }

    ganl::ConnectionHandle getConnectionHandle(ganl::SessionId sessionId) override {
        // SessionId === ConnectionHandle for a live session (onConnectionOpen),
        // but return one only if it still maps to a live DESC: a closed or
        // unknown session must report InvalidConnectionHandle, not a stale,
        // plausible-looking handle (#797).
        const ganl::ConnectionHandle handle =
            static_cast<ganl::ConnectionHandle>(sessionId);
        return adapter_.get_desc(handle) ? handle : ganl::InvalidConnectionHandle;
    }

    // --- Address Checks (delegate to the TinyMUX access list) ---
    // Previously these were always-true/false placeholders, which would have
    // silently bypassed forbidden-site filtering if ever wired in (#797).
    // Parse the numeric address and route through g_access_list.  An
    // unparseable address is treated as not-allowed / not-flagged.
    bool isAddressForbidden(const std::string& address) override {
        MUX_SOCKADDR msa;
        return ParseAddress(address, msa) && g_access_list.isForbid(&msa);
    }
    bool isAddressRegistered(const std::string& address) override {
        MUX_SOCKADDR msa;
        return ParseAddress(address, msa) && g_access_list.isRegistered(&msa);
    }
    bool isAddressSuspect(const std::string& address) override {
        MUX_SOCKADDR msa;
        return ParseAddress(address, msa) && g_access_list.isSuspect(&msa);
    }
    bool isAddressAllowed(const std::string& address) override {
        MUX_SOCKADDR msa;
        return ParseAddress(address, msa) && !g_access_list.isForbid(&msa);
    }

    std::string getLastSessionErrorString(ganl::SessionId) override {
        // The error channel was write-only (no readers) and leaked map
        // entries on failed onConnectionOpen, so it was removed (#797).  The
        // interface method remains; it now reports no error.
        return std::string();
    }
};


// RawPassthroughHandler: Passes raw decrypted bytes through without any
// telnet parsing. TinyMUX's process_input_helper() handles all telnet
// negotiation, charset detection, and MUD-specific quirks.
//
class RawPassthroughHandler : public ganl::ProtocolHandler {
public:
    RawPassthroughHandler() = default;
    ~RawPassthroughHandler() override = default;

    bool createProtocolContext(ganl::ConnectionHandle) override { return true; }
    void destroyProtocolContext(ganl::ConnectionHandle) override {}

    bool processInput(ganl::ConnectionHandle conn, ganl::IoBuffer& in,
        ganl::IoBuffer& app_out, ganl::IoBuffer& telnet_out,
        bool consumeInput = true) override
    {
        UNUSED_PARAMETER(conn);
        UNUSED_PARAMETER(telnet_out);

        // Move all bytes directly to app_out without telnet parsing.
        size_t avail = in.readableBytes();
        if (avail > 0) {
            app_out.append(in.readPtr(), avail);
            if (consumeInput) {
                in.consumeRead(avail);
            }
        }
        return true;
    }

    bool formatOutput(ganl::ConnectionHandle conn, ganl::IoBuffer& in,
        ganl::IoBuffer& out, bool consumeInput = true) override
    {
        UNUSED_PARAMETER(conn);

        // Pass output through without modification.
        // TinyMUX already handles color conversion in queue_string() ->
        // convert_color() -> queue_write_LEN() before output reaches here.
        size_t avail = in.readableBytes();
        if (avail > 0) {
            out.append(in.readPtr(), avail);
            if (consumeInput) {
                in.consumeRead(avail);
            }
        }
        return true;
    }

    // Negotiation is a no-op. TinyMUX sends its own IAC sequences via
    // the output queue through process_input_helper().
    void startNegotiation(ganl::ConnectionHandle, ganl::IoBuffer&) override {}
    ganl::NegotiationStatus getNegotiationStatus(ganl::ConnectionHandle) override
    {
        return ganl::NegotiationStatus::Completed;
    }
    bool consumeStateChanges(ganl::ConnectionHandle,
        ganl::ProtocolState&, ganl::ProtocolStateChangeFlags&) override
    {
        return false;
    }

    bool setEncoding(ganl::ConnectionHandle, ganl::EncodingType) override { return true; }
    ganl::EncodingType getEncoding(ganl::ConnectionHandle) override
    {
        return ganl::EncodingType::Utf8;
    }
    ganl::ProtocolState getProtocolState(ganl::ConnectionHandle) override
    {
        return ganl::ProtocolState{};
    }
    void updateWidth(ganl::ConnectionHandle, uint16_t) override {}
    void updateHeight(ganl::ConnectionHandle, uint16_t) override {}
    std::string getLastProtocolErrorString(ganl::ConnectionHandle) override { return ""; }
};

// --- Global Adapter Instance ---
GanlAdapter g_GanlAdapter;

// --- GanlAdapter Implementation ---

GanlAdapter::GanlAdapter() = default;

GanlAdapter::~GanlAdapter() {
    // Shutdown should be called explicitly, but ensure cleanup if not
    shutdown();
}

bool GanlAdapter::initialize() {
    if (initialized_) return true;

    // Register GANL logging callback so the library can write to the game log.
    ganl::setLogger([](const char* msg) {
        g_pILog->WriteString(tprintf(T("GANL %s" ENDLINE), msg));
        g_pILog->Flush();
    });

    g_pILog->WriteString(T("Initializing GANL Adapter...\n"));

    // 1. Create Network Engine
    networkEngine_ = ganl::NetworkEngineFactory::createEngine();
    if (!networkEngine_) {
        g_pILog->WriteString(T("FATAL: Failed to create GANL network engine.\n"));
        return false;
    }
    g_pILog->WriteString(tprintf(T("Using GANL Network Engine: %d\n"), networkEngine_->getIoModelType()));


    // 2. Initialize Network Engine
    if (!networkEngine_->initialize()) {
        g_pILog->WriteString(T("FATAL: Failed to initialize GANL network engine.\n"));
        networkEngine_.reset(); // Release the failed engine
        return false;
    }

    // 3. Create Secure Transport (TLS/SSL)
    // The factory selects the platform backend (Schannel/OpenSSL) automatically.
    secureTransport_ = ganl::SecureTransportFactory::createTransport();
    if (secureTransport_) {
        ganl::TlsConfig tlsConfig;
        tlsConfig.certificateFile = reinterpret_cast<const char *>(g_dc.ssl_certificate_file); // Assuming UTF8 is compatible
        tlsConfig.keyFile = reinterpret_cast<const char *>(g_dc.ssl_certificate_key);
        tlsConfig.password = reinterpret_cast<const char *>(g_dc.ssl_certificate_password);
        // tlsConfig.verifyPeer = false; // Default

        if (!secureTransport_->initialize(tlsConfig)) {
            g_pILog->WriteString(tprintf(T("Warning: Failed to initialize GANL secure transport: %s\n"),
                secureTransport_->getLastTlsErrorString(0).c_str()));
            secureTransport_.reset(); // Don't use TLS if init failed
        }
        else {
            g_pILog->WriteString(T("GANL Secure Transport initialized.\n"));
        }
    }
    else {
        g_pILog->WriteString(T("No GANL Secure Transport available or created.\n"));
    }

    // 4. Create Protocol Handler (raw passthrough — TinyMUX handles telnet)
    protocolHandler_ = std::make_unique<RawPassthroughHandler>();

    // 5. Create Session Manager
    sessionManager_ = std::make_unique<GanlTinyMuxSessionManager>(*this);
    if (!sessionManager_->initialize()) {
        g_pILog->WriteString(T("FATAL: Failed to initialize GANL session manager.\n"));
        // Need proper cleanup
        networkEngine_->shutdown();
        networkEngine_.reset();
        if (secureTransport_) secureTransport_->shutdown();
        secureTransport_.reset();
        protocolHandler_.reset();
        sessionManager_.reset();
        return false;
    }

    // 6. Set up listeners and connections — branching on restart vs. fresh start.
    ganl::ErrorCode error = 0;

#if defined(HAVE_WORKING_FORK)
    if (g_restarting) {
        // --- Restart path: adopt surviving fds from before exec ---
        restarting_ = true;

        // Adopt listener fds from main_game_ports[] (populated by load_restart_db).
        for (int i = 0; i < num_main_game_ports; ++i) {
            int fd = static_cast<int>(main_game_ports[i].socket);
            if (fd < 0) {
                continue;
            }

            bool isSsl = false;
#ifdef UNIX_SSL
            isSsl = main_game_ports[i].fSSL;
#endif
            int port = main_game_ports[i].msa.port();

            ganl::ListenerHandle handle = networkEngine_->adoptListener(fd, error);
            if (handle == ganl::InvalidListenerHandle) {
                g_pILog->WriteString(tprintf(T("GANL: Failed to adopt listener fd %d for port %d: %s\n"),
                    fd, port, networkEngine_->getErrorString(error).c_str()));
                continue;
            }

            listener_contexts_[handle] = { port, isSsl };
            if (!networkEngine_->startListening(handle, &listener_contexts_[handle], error)) {
                g_pILog->WriteString(tprintf(T("GANL: Failed to start adopted listener fd %d for port %d: %s\n"),
                    fd, port, networkEngine_->getErrorString(error).c_str()));
                networkEngine_->closeListener(handle);
                continue;
            }

            if (isSsl) {
                ssl_port_listeners_[port] = handle;
            } else {
                port_listeners_[port] = handle;
            }

            g_pILog->WriteString(tprintf(
                T("GANL: Adopted listener fd %llu for %sport %d\n"),
                static_cast<unsigned long long>(main_game_ports[i].socket),
                isSsl ? "SSL " : "", port));
        }

        // Adopt surviving connection fds from the descriptor list
        // (loaded by load_restart_db into g_descriptors_list).
        // Collect failures first so we can fully tear down zombies (#1042).
        std::vector<DESC*> adopt_failed;
        for (DESC* d : g_descriptors_list) {
            // IS_INVALID_SOCKET: SOCKET is unsigned on Win64, so `socket < 0`
            // is always false there and would not skip INVALID_SOCKET.
            //
            if (!d || IS_INVALID_SOCKET(d->socket)) {
                continue;
            }

            ganl::ConnectionHandle connHandle = networkEngine_->adoptConnection(
                d->socket, nullptr, error);
            if (connHandle == ganl::InvalidConnectionHandle) {
                g_pILog->WriteString(tprintf(
                    T("GANL: Failed to adopt connection fd %llu: %s\n"),
                    static_cast<unsigned long long>(d->socket),
                    networkEngine_->getErrorString(error).c_str()));
                adopt_failed.push_back(d);
                continue;
            }

            auto conn = ganl::ConnectionFactory::createConnection(
                connHandle,
                *networkEngine_,
                nullptr,  // No TLS for surviving connections
                *protocolHandler_,
                *sessionManager_);

            if (!conn) {
                g_pILog->WriteString(tprintf(
                    T("GANL: Failed to create ConnectionBase for adopted fd %llu\n"),
                    static_cast<unsigned long long>(d->socket)));
                networkEngine_->closeConnection(connHandle);
                // closeConnection() already closed this fd (handle == fd);
                // mark it gone so the teardown below does not double-close.
                d->socket = INVALID_SOCKET;
                adopt_failed.push_back(d);
                continue;
            }

            {
                handle_to_conn_[connHandle] = conn;
            }

            // initialize(false) triggers onConnectionOpen via the restart path
            if (!conn->initialize(false)) {
                g_pILog->WriteString(tprintf(
                    T("GANL: Connection initialize failed for adopted fd %llu\n"),
                    static_cast<unsigned long long>(d->socket)));
                handle_to_conn_.erase(connHandle);
                adopt_failed.push_back(d);
                continue;
            }

            g_pILog->WriteString(tprintf(
                T("GANL: Adopted connection fd %llu (player %d)\n"),
                static_cast<unsigned long long>(d->socket), d->player));
        }
        // Tear down DESCs that never got a live GANL mapping: close the fd
        // and free the DESC so they are not zombie CONNECTED sessions.
        //
        // Guard on the DESC still being present in g_descriptors_map.  On the
        // initialize()-fail path, conn->initialize() can call
        // Connection::close() -> cleanupResources -> onConnectionClose, which
        // removes d from g_descriptors_map and free_desc2()s it before
        // initialize() returns false (a failed postRead / telnet negotiation
        // takes that route; NetworkError maps to R_SOCKDIED, not R_LOGOUT, so
        // it reaches the free at ganl_adapter onConnectionClose).  Calling
        // shutdownsock(d) on that already-freed pointer is a use-after-free:
        // it reads d->flags and does an unchecked g_descriptors_map.find(d) ->
        // it->second.  count(d) only hashes the pointer value (it never
        // dereferences the possibly-freed d) and is 0 exactly when d was freed;
        // the adoptConnection-fail and createConnection-null paths never free
        // d, so they remain present and are correctly torn down here.
        for (DESC* d : adopt_failed) {
            if (0 != g_descriptors_map.count(d)) {
                shutdownsock(d, R_RESTART);
            }
        }

        restarting_ = false;
    } else
#endif // HAVE_WORKING_FORK
    {
        // --- Normal (fresh) start path ---
        for (int i = 0; i < g_dc.nPorts; ++i) {
            int port = g_dc.ports[i];
            std::string host = (g_dc.ip_address[0] != '\0') ? reinterpret_cast<const char *>(g_dc.ip_address) : "";

            ganl::ListenerHandle handle = networkEngine_->createListener(host, port, error);
            if (handle != ganl::InvalidListenerHandle) {
                listener_contexts_[handle] = { port, false };
                if (networkEngine_->startListening(handle, &listener_contexts_[handle], error)) {
                    port_listeners_[port] = handle;
                    g_pILog->WriteString(tprintf(T("GANL listening on %s:%d (Handle: %llu)\n"),
                        host.empty() ? "*" : host.c_str(), port, (unsigned long long)handle));
                }
                else {
                    g_pILog->WriteString(tprintf(T("GANL failed to start listening on port %d: %s\n"),
                        port, networkEngine_->getErrorString(error).c_str()));
                    networkEngine_->closeListener(handle);
                }
            }
            else {
                g_pILog->WriteString(tprintf(T("GANL failed to create listener for port %d: %s\n"),
                    port, networkEngine_->getErrorString(error).c_str()));
            }
        }

        // Create SSL Listeners
        if (secureTransport_) {
            for (int i = 0; i < g_dc.nSslPorts; ++i) {
                int port = g_dc.sslPorts[i];
                std::string host = (g_dc.ip_address[0] != '\0') ? reinterpret_cast<const char *>(g_dc.ip_address) : "";

                ganl::ListenerHandle handle = networkEngine_->createListener(host, port, error);
                if (handle != ganl::InvalidListenerHandle) {
                    listener_contexts_[handle] = { port, true };
                    if (networkEngine_->startListening(handle, &listener_contexts_[handle], error)) {
                        ssl_port_listeners_[port] = handle;
                        g_pILog->WriteString(tprintf(T("GANL listening with SSL on %s:%d (Handle: %llu)\n"),
                            host.empty() ? "*" : host.c_str(), port, (unsigned long long)handle));
                    }
                    else {
                        g_pILog->WriteString(tprintf(T("GANL failed to start SSL listening on port %d: %s\n"),
                            port, networkEngine_->getErrorString(error).c_str()));
                        networkEngine_->closeListener(handle);
                    }
                }
                else {
                    g_pILog->WriteString(tprintf(T("GANL failed to create SSL listener for port %d: %s\n"),
                        port, networkEngine_->getErrorString(error).c_str()));
                }
            }
        }
    }

    // #1803: if any listener was requested but none became active, fail
    // closed so supervisors do not see a "running" process with no accept
    // path.  Partial success (some ports up) remains OK.
    //
    const int nRequestedPlain = g_dc.nPorts;
    const int nRequestedSsl = g_dc.nSslPorts;
    const int nRequested = nRequestedPlain + nRequestedSsl;
    if (port_listeners_.empty() && ssl_port_listeners_.empty()) {
        if (0 < nRequested) {
            if (0 < nRequestedSsl && !secureTransport_ && 0 == nRequestedPlain) {
                g_pILog->WriteString(T(
                    "FATAL: TLS-only ports configured but secure transport "
                    "failed to initialize; no listeners started.\n"));
            } else {
                g_pILog->WriteString(T(
                    "FATAL: No GANL listeners successfully started "
                    "(all configured ports failed to bind/listen).\n"));
            }
            // Tear down the partially-built engine so a second init attempt
            // (if any) and process exit are coherent.
            //
            if (sessionManager_) {
                sessionManager_->shutdown();
                sessionManager_.reset();
            }
            protocolHandler_.reset();
            if (secureTransport_) {
                secureTransport_->shutdown();
                secureTransport_.reset();
            }
            if (networkEngine_) {
                networkEngine_->shutdown();
                networkEngine_.reset();
            }
            listener_contexts_.clear();
            return false;
        }
        // No ports configured (e.g. some offline tools) — not a failure.
        //
        g_pILog->WriteString(T("GANL: no listen ports configured.\n"));
    }

    initialized_ = true;
    g_pILog->WriteString(T("GANL Adapter initialized.\n"));
    return true;
}

void GanlAdapter::shutdown() {
    if (!initialized_) return;
    initialized_ = false; // Mark as shutting down immediately

    g_pILog->WriteString(T("Shutting down GANL Adapter...\n"));

    shutdown_dns_slave();
    drop_waiting_email();

    // Close listeners first
    std::vector<ganl::ListenerHandle> plainHandles, sslHandles;
    plainHandles.reserve(port_listeners_.size());
    for (const auto& pair : port_listeners_) plainHandles.push_back(pair.second);
    sslHandles.reserve(ssl_port_listeners_.size());
    for (const auto& pair : ssl_port_listeners_) sslHandles.push_back(pair.second);

    for (ganl::ListenerHandle handle : plainHandles) networkEngine_->closeListener(handle);
    for (ganl::ListenerHandle handle : sslHandles) networkEngine_->closeListener(handle);

    // Send farewell message to all connected clients.
    for (auto it = g_descriptors_list.begin();
         it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if (d) {
            queue_string(d, T("Going down - Bye"));
            queue_write_LEN(d, T("\r\n"), 2);
            process_output(d, false);
        }
    }

    // process_output buffers data in GANL's encryptedOutput_ and registers
    // write interest via postWrite(). We must process events so the network
    // engine actually flushes the farewell message to the wire.
    {
        constexpr int MAX_EVENTS = 64;
        ganl::IoEvent events[MAX_EVENTS];
        int num = networkEngine_->processEvents(100, events, MAX_EVENTS);
        for (int i = 0; i < num; ++i) {
            if (events[i].connection != ganl::InvalidConnectionHandle) {
                auto it = handle_to_conn_.find(events[i].connection);
                if (it != handle_to_conn_.end() && it->second) {
                    it->second->handleNetworkEvent(events[i]);
                }
            }
        }
    }

    // Close all connections before destroying the network engine.
    // We must close them explicitly so their destructors don't try to access
    // a destroyed engine.
    {
        std::vector<std::shared_ptr<ganl::ConnectionBase>> connsToClose;
        connsToClose.reserve(handle_to_conn_.size());
        for (auto& pair : handle_to_conn_) {
            connsToClose.push_back(pair.second);
        }
        handle_to_conn_.clear();
        for (auto& conn : connsToClose) {
            if (conn && conn->getState() != ganl::ConnectionState::Closed) {
                conn->close(ganl::DisconnectReason::ServerShutdown);
            }
        }
        connsToClose.clear();
    }

    if (sessionManager_) {
        sessionManager_->shutdown();
        sessionManager_.reset();
    }

    if (protocolHandler_) {
        protocolHandler_.reset();
    }

    if (secureTransport_) {
        secureTransport_->shutdown();
        secureTransport_.reset();
    }

    // Shutdown Network Engine LAST
    if (networkEngine_) {
        networkEngine_->shutdown();
        networkEngine_.reset();
    }

    port_listeners_.clear();
    ssl_port_listeners_.clear();
    handle_to_desc_.clear();
    desc_to_handle_.clear();
    listener_contexts_.clear();

    g_pILog->WriteString(T("GANL Adapter shut down.\n"));
}

// Step 1 of the restart sequence, callable on its own (#2043).
//
// dump_restart_db() needs main_game_ports[] populated, and until now the only
// thing that filled it was prepare_for_restart() -- which also detaches the
// listeners (step 6).  That forced the dump to happen after the point of no
// return, so a failed write was discovered when there was no game left to
// return to.  Split out so do_restart() can record the listeners, dump, and
// still decline if the dump failed.
//
// Non-destructive and idempotent: it resets num_main_game_ports and rebuilds,
// so prepare_for_restart() calling it again is harmless.
void GanlAdapter::record_listeners_for_restart() {
    // 1. Populate main_game_ports[] from listener handles so dump_restart_db()
    //    can serialize them.  Listener handles ARE the file descriptors.
    num_main_game_ports = 0;
    for (const auto& pair : port_listeners_) {
        if (num_main_game_ports >= MAX_LISTEN_PORTS
#ifdef UNIX_SSL
            * 2
#endif
           ) {
            break;
        }
        int idx = num_main_game_ports++;
        main_game_ports[idx].socket = static_cast<SOCKET>(pair.second);
#ifdef UNIX_SSL
        main_game_ports[idx].fSSL = false;
#endif
        socklen_t n = main_game_ports[idx].msa.maxaddrlen();
        getsockname(static_cast<int>(pair.second),
                     main_game_ports[idx].msa.sa(), &n);
    }
    for (const auto& pair : ssl_port_listeners_) {
        if (num_main_game_ports >= MAX_LISTEN_PORTS
#ifdef UNIX_SSL
            * 2
#endif
           ) {
            break;
        }
        int idx = num_main_game_ports++;
        main_game_ports[idx].socket = static_cast<SOCKET>(pair.second);
#ifdef UNIX_SSL
        main_game_ports[idx].fSSL = true;
#endif
        socklen_t n = main_game_ports[idx].msa.maxaddrlen();
        getsockname(static_cast<int>(pair.second),
                     main_game_ports[idx].msa.sa(), &n);
    }

}

// Step 2, likewise callable on its own (#2043).
//
// This must run BEFORE dump_restart_db(), not after: a TLS descriptor written
// into restart.db is restored by a successor that has no TLS state for it
// (#2032).  It is also the reason an aborted restart is not free -- these
// connections are already gone by the time the dump can fail.  Idempotent:
// a second pass finds nothing left to drop.
void GanlAdapter::close_tls_for_restart() {
    // 2. Close connections whose in-process protocol state cannot survive
    //    exec: established TLS (DS_TLS — not "ss != Accepted", which misses
    //    post-handshake sessions that are ss=Accepted), mid-handshake TLS
    //    (ss != Accepted), WebSocket framing, and protocol-detection holds.
    //    Plain telnet survivors remain open.  (#1040, #1041)
    {
        std::vector<DESC*> drop_descs;
        for (DESC* d : g_descriptors_list) {
            if (!d) {
                continue;
            }
            const bool bTls = (d->flags & DS_TLS) != 0
#ifdef UNIX_SSL
                || d->ss != SocketState::Accepted
#endif
                ;
            const bool bWs = (d->flags
                & (DS_WEBSOCKET | DS_WEBSOCKET_HS | DS_NEED_PROTO)) != 0;
            if (bTls || bWs) {
                drop_descs.push_back(d);
            }
        }
        for (DESC* d : drop_descs) {
            close_connection(d, ganl::DisconnectReason::ServerShutdown);
        }
    }

}

void GanlAdapter::prepare_for_restart() {
    g_pILog->WriteString(T("GANL: Preparing for @restart...\n"));
    drop_waiting_email();

    // Steps 1 and 2 live in their own methods so do_restart() can run them
    // ahead of the dump (#2043).  Calling them again here is harmless and
    // keeps this the single full sequence for any other caller.
    record_listeners_for_restart();
    close_tls_for_restart();

    // 3. Flush output for remaining plain-telnet connections.
    for (DESC* d : g_descriptors_list) {
        if (d) {
            process_output(d, false);
        }
    }
    {
        constexpr int MAX_EVENTS = 64;
        ganl::IoEvent events[MAX_EVENTS];
        int num = networkEngine_->processEvents(100, events, MAX_EVENTS);
        for (int i = 0; i < num; ++i) {
            if (events[i].connection != ganl::InvalidConnectionHandle) {
                auto it = handle_to_conn_.find(events[i].connection);
                if (it != handle_to_conn_.end() && it->second) {
                    it->second->handleNetworkEvent(events[i]);
                }
            }
        }
    }

    // 4. Clear desc mappings so Connection destructors won't trigger
    //    onConnectionClose cleanup for surviving connections.
    handle_to_desc_.clear();
    desc_to_handle_.clear();

    // 5. Detach all remaining connection fds from the engine.
    {
        std::vector<ganl::ConnectionHandle> connHandles;
        connHandles.reserve(handle_to_conn_.size());
        for (const auto& pair : handle_to_conn_) {
            connHandles.push_back(pair.first);
        }
        for (ganl::ConnectionHandle h : connHandles) {
            networkEngine_->detachConnection(h);
        }
    }

    // 6. Detach all listener fds from the engine.
    for (const auto& pair : port_listeners_) {
        networkEngine_->detachListener(pair.second);
    }
    for (const auto& pair : ssl_port_listeners_) {
        networkEngine_->detachListener(pair.second);
    }

#if defined(HAVE_WORKING_FORK) && !defined(_WIN32) && !defined(WIN32)
    // 6b. #1823: Steady-state sockets are CLOEXEC (accept4 / setNonBlocking).
    // Planned @restart must clear CLOEXEC only on the bounded survivor set
    // about to be written into restart.db (listeners + remaining plain telnet).
    // After a crash, panic_save_connections() does this.
    //
    auto clear_cloexec = [](SOCKET s) -> bool {
        const int fd = static_cast<int>(s);
        const int flags = fcntl(fd, F_GETFD);
        if (flags < 0) {
            return false;
        }
        if (0 != (flags & FD_CLOEXEC)) {
            if (fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) < 0) {
                return false;
            }
        }
        return true;
    };
    bool bCloexecOk = true;
    for (int i = 0; i < num_main_game_ports; ++i) {
        if (!clear_cloexec(main_game_ports[i].socket)) {
            bCloexecOk = false;
            g_pILog->WriteString(tprintf(
                T("GANL: WARNING: failed to clear CLOEXEC on listener fd %llu\n"),
                static_cast<unsigned long long>(main_game_ports[i].socket)));
        }
    }
    for (DESC* d : g_descriptors_list) {
        if (d && !IS_INVALID_SOCKET(d->socket)) {
            if (!clear_cloexec(d->socket)) {
                bCloexecOk = false;
                g_pILog->WriteString(tprintf(
                    T("GANL: WARNING: failed to clear CLOEXEC on client fd %llu\n"),
                    static_cast<unsigned long long>(d->socket)));
            }
        }
    }
    if (!bCloexecOk) {
        g_pILog->WriteString(T(
            "GANL: WARNING: some restart fds keep CLOEXEC; those sessions "
            "may be dropped across @restart.\n"));
    }
#endif

    // 7. Clear handle_to_conn_ — Connection objects destruct safely
    //    (closeConnection = no-op since fd already detached,
    //     onConnectionClose = no-op since desc mappings cleared).
    handle_to_conn_.clear();

    // 8. Shut down engine, transport, session manager, protocol handler.
    shutdown_dns_slave();
    shutdown_email_channel();
    if (sessionManager_) {
        sessionManager_->shutdown();
        sessionManager_.reset();
    }
    if (protocolHandler_) {
        protocolHandler_.reset();
    }
    if (secureTransport_) {
        secureTransport_->shutdown();
        secureTransport_.reset();
    }
    if (networkEngine_) {
        networkEngine_->shutdown();
        networkEngine_.reset();
    }

    port_listeners_.clear();
    ssl_port_listeners_.clear();
    listener_contexts_.clear();
    connection_listener_map_.clear();
    pending_remote_addresses_.clear();
    pending_tls_flags_.clear();
    pending_finalizations_.clear();
    initialized_ = false;

    g_pILog->WriteString(T("GANL: Ready for exec.\n"));
}

// #2009: close() is the very call that #2006 demonstrated throwing, so
// invoking it bare from inside an exception handler reintroduces the abort
// that handler exists to prevent.  A barrier that can abort is not a barrier.
//
// Abandoning the close is the right failure: the connection stays in the maps
// and is reaped by the ordinary idle/timeout path, which is survivable, where
// letting the throw escape is not.
//
static void close_contained(const std::shared_ptr<ganl::ConnectionBase> &conn,
                            unsigned long long handle)
{
    try
    {
        conn->close(ganl::DisconnectReason::NetworkError);
    }
    catch (const std::exception &e)
    {
        g_pILog->WriteString(tprintf(
            T("GANL: exception while closing handle %llu (%s); close abandoned.\n"),
            handle, e.what()));
    }
    catch (...)
    {
        g_pILog->WriteString(tprintf(
            T("GANL: unknown exception while closing handle %llu; close abandoned.\n"),
            handle));
    }
}

// Same rule as close_contained, for the other recovery action.  A DESC in
// protocol detect has never logged in, so shutdownsock takes its
// never-connected branch and evaluates no softcode -- but it still calls
// alloc_mbuf, site_mon_send, and unconditionally process_output, which
// drains a std::deque<std::string> and calls send_data per entry.  Under
// the memory pressure that produced the bad_alloc we are recovering from,
// any of those can throw again, and from inside a catch block that throw
// leaves process_tinyMUX_tasks -> run_main_loop -> ganl_main_loop ->
// driver.cpp, which has no handler.  That is the very failure the barrier
// exists to prevent, so the recovery must not be able to cause it.
//
// Abandoning the teardown leaks the descriptor until the idle path reaps
// it, which is survivable; letting the throw escape is not.
//
static void shutdown_contained(DESC *d, unsigned long long handle)
{
    try
    {
        shutdownsock(d, R_SOCKDIED);
    }
    catch (const std::exception &e)
    {
        g_pILog->WriteString(tprintf(
            T("GANL: exception while closing handle %llu (%s); close abandoned.\n"),
            handle, e.what()));
    }
    catch (...)
    {
        g_pILog->WriteString(tprintf(
            T("GANL: unknown exception while closing handle %llu; close abandoned.\n"),
            handle));
    }
}

// Undo a partially-completed accept (#2018).  Runs from inside a catch, so
// it must not throw -- same rule as close_contained above.
//
// Erasing a key that was never inserted is a no-op, so this is correct
// wherever in the accept sequence the throw landed, without having to know.
// The fd close matters: onConnectionClose only runs for a connection that
// opened, so a throw part-way through leaks the descriptor otherwise.
void GanlAdapter::accept_cleanup_contained(ganl::ConnectionHandle handle)
{
    try
    {
        handle_to_conn_.erase(handle);
        connection_listener_map_.erase(handle);
        pending_remote_addresses_.erase(handle);
        pending_tls_flags_.erase(handle);
        networkEngine_->closeConnection(handle);
    }
    catch (const std::exception &e)
    {
        g_pILog->WriteString(tprintf(
            T("GANL: exception cleaning up handle %llu (%s); cleanup abandoned.\n"),
            static_cast<unsigned long long>(handle), e.what()));
    }
    catch (...)
    {
        g_pILog->WriteString(tprintf(
            T("GANL: unknown exception cleaning up handle %llu; cleanup abandoned.\n"),
            static_cast<unsigned long long>(handle)));
    }
}

void GanlAdapter::run_main_loop() {
    g_pILog->WriteString(T("GANL: Entering main loop.\n"));
    g_pILog->Flush();

#if defined(_WIN32)
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
#endif

    if (g_dc.use_hostname) {
        start_dns_slave();
    }

    ltaLastSlice_.GetUTC();

    // Calculate available descriptor limit, reserving 7 for system use
    // (logging, slave pipes, etc.) — same as legacy shovechars().
    //
    // #1069: On Windows, FD_SETSIZE (default 64) only applies to select/
    // wselect. IOCP is completion-based and must not inherit that ceiling.
    //
    unsigned int avail_descriptors;
    const bool bCompletionModel = (networkEngine_
        && networkEngine_->getIoModelType() == ganl::IoModel::Completion);
    if (bCompletionModel)
    {
        // Prefer configured max_players plus headroom for non-player DESCs
        // (site checks, slaves, half-open). Unlimited max_players (-1) uses
        // a generous OS-scale default; the OS still enforces real limits.
        //
        if (g_dc.max_players > 0)
        {
            avail_descriptors = static_cast<unsigned int>(g_dc.max_players) + 64u;
        }
        else
        {
            avail_descriptors = 16384u;
        }
    }
    else
    {
#if defined(_WIN32)
        avail_descriptors = FD_SETSIZE - 7;
#elif defined(HAVE_GETDTABLESIZE)
        avail_descriptors = getdtablesize() - 7;
#else
        avail_descriptors = sysconf(_SC_OPEN_MAX) - 7;
#endif
    }

    // Players who stayed through a restart are told that it is finished.  On a
    // quiet server, it would be sent much later.
    //
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ) {
        DESC* d = *it;
        ++it;
        process_output(d, false);
    }

    while (!g_shutdown_flag) {
        // Cache the engine's restart-readiness in a volatile flag so that
        // signal handlers can read it without a COM call.
        //
        // #1127: this must be polled, not sampled once before the loop.
        // The engine arms mudstate.bCanRestart from dispatch_CanRestart,
        // which init_timer() defers by +15s — and init_timer() itself runs
        // after process_preload() in CGameEngine::Startup, while the only
        // scheduler call during preload drains the priority heap and never
        // runs time-deferred tasks.  So a pre-loop sample was provably
        // always 0 for the life of the process, and the crash handler's
        // PanicRestart (the only crash path that produces a core) was
        // unreachable.
        //
        // One-way latch: once armed it stays armed, so the COM call stops
        // after the first ~15s rather than running every iteration.
        //
        if (!g_bCanRestart)
        {
            bool bCan = false;
            if (g_pIGameEngine)
            {
                g_pIGameEngine->GetBCanRestart(&bCan);
            }
            if (bCan)
            {
                g_bCanRestart = 1;
            }
        }

        int timeout_ms = 100; // Default timeout for processEvents

        // Calculate minimum timeout based on scheduled tasks
        CLinearTimeAbsolute ltaNextTask;
        if (MUX_SUCCEEDED(g_pIGameEngine->WhenNext(&ltaNextTask))) {
            CLinearTimeAbsolute ltaNow;
            ltaNow.GetUTC();
            if (ltaNextTask > ltaNow) {
                CLinearTimeDelta ltdToNext = ltaNextTask - ltaNow;
                timeout_ms = ltdToNext.ReturnMilliseconds();
            }
            else {
                timeout_ms = 0; // Task is due now or overdue
            }
        }

        // #1074: While any connection is in DS_NEED_PROTO, do not sleep past
        // the remaining proto-detect grace window.  Otherwise WhenNext can
        // block processEvents for seconds/minutes and the age-out in
        // process_tinyMUX_tasks never runs for a silent client.
        //
        {
            const CLinearTimeDelta protoGrace = ProtoDetectGrace();
            CLinearTimeAbsolute ltaNow;
            ltaNow.GetUTC();
            for (DESC* d : g_descriptors_list)
            {
                if (!d || !(d->flags & DS_NEED_PROTO))
                {
                    continue;
                }
                const CLinearTimeDelta age = ltaNow - d->last_time;
                int remain_ms = 0;
                if (age < protoGrace)
                {
                    remain_ms = (protoGrace - age).ReturnMilliseconds();
                    if (remain_ms < 1)
                    {
                        remain_ms = 1;
                    }
                }
                if (timeout_ms > remain_ms)
                {
                    timeout_ms = remain_ms;
                }
            }
        }

        // The same for a connection which is closing.  On a quiet server nothing
        // else wakes this loop when the time to send the rest is up.
        //
        {
            const auto now = std::chrono::steady_clock::now();
            for (const auto& entry : handle_to_conn_)
            {
                if (  !entry.second
                   || !entry.second->isDraining())
                {
                    continue;
                }
                int remain_ms = 0;
                if (now < entry.second->drainDeadline())
                {
                    // Round up, or the last millisecond is spent polling.
                    //
                    remain_ms = 1 + static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        entry.second->drainDeadline() - now).count());
                }
                if (timeout_ms > remain_ms)
                {
                    timeout_ms = remain_ms;
                }
            }
        }

        if (!email_channel_ && !email_waiting_.empty()) {
            timeout_ms = 0;
        }

        // Process Network Events
        constexpr int MAX_EVENTS_PER_CALL = 64;
        ganl::IoEvent events[MAX_EVENTS_PER_CALL];
        int num_events = networkEngine_->processEvents(timeout_ms, events, MAX_EVENTS_PER_CALL);

        if (num_events < 0) {
            g_pILog->WriteString(T("GANL: Network engine processEvents error. Shutting down.\n"));
            g_shutdown_flag = 1;
            break;
        }

        // Dispatch network events to Connection objects
        for (int i = 0; i < num_events; ++i) {
            if (dns_slave_ && (events[i].connection == dns_slave_->handle || events[i].context == dns_slave_.get())) {
                handle_dns_slave_event(events[i]);
                continue;
            }

            if (email_channel_ && (events[i].connection == email_channel_->handle || events[i].context == email_channel_.get())) {
                handle_email_channel_event(events[i]);
                continue;
            }

            if (events[i].type == ganl::IoEventType::Accept) {
                ganl::ConnectionHandle connHandle = events[i].connection;
                if (connHandle != ganl::InvalidConnectionHandle) {

                    // Reject if we've exhausted available descriptors.
                    //
                    if (g_descriptors_list.size() >= avail_descriptors)
                    {
                        STARTLOG(LOG_NET, "NET", "FULL");
                        g_pILog->WriteString(tprintf(T("%.90s"), T("Descriptor limit reached, rejecting connection.")));
                        ENDLOG;
                        networkEngine_->closeConnection(connHandle);
                        continue;
                    }

                    ListenerContext listenerCtx{0, false};
                    bool useTls = false;
                    if (events[i].context) {
                        auto* ctx = static_cast<ListenerContext*>(events[i].context);
                        listenerCtx = *ctx;
                        useTls = ctx->is_ssl;
                    }

                    // Exception barrier (#2018).  Everything from here to the
                    // end of the accept allocates: createConnection is a
                    // make_shared, the four map insertions allocate nodes (one
                    // copying a std::string), and initialize() reaches
                    // onConnectionOpen -> allocate_desc -> init_desc.  This is
                    // the accept branch of run_main_loop, and unlike the
                    // established-connection branch below it had no handler --
                    // nor does anything above it, since run_main_loop <-
                    // ganl_main_loop <- driver.cpp has no catch.  A throw here
                    // reached std::terminate.
                    //
                    // Demonstrated by injecting a one-shot bad_alloc in
                    // init_desc: inside the first 15s the game died and stayed
                    // dead, and past that window it took the #2012 SIGABRT arm
                    // and re-execed -- surviving, but dropping every session
                    // for one bad accept.  Contain it to the one connection.
                    //
                    // Cleanup mirrors the initialize()-failed path below: erase
                    // whichever of the four maps got populated (erase of an
                    // absent key is a no-op, so this is correct wherever the
                    // throw landed) and close the fd, which is otherwise leaked
                    // because onConnectionClose never runs for a connection
                    // that never opened.
                    //
                    try
                    {
                        std::shared_ptr<ganl::ConnectionBase> conn = ganl::ConnectionFactory::createConnection(
                            connHandle,
                            *networkEngine_,
                            secureTransport_.get(),
                            *protocolHandler_,
                            *sessionManager_);

                        if (!conn) {
                            g_pILog->WriteString(tprintf(T("GANL: Failed to allocate ConnectionBase for handle %llu\n"),
                                static_cast<unsigned long long>(connHandle)));
                            networkEngine_->closeConnection(connHandle);
                            continue;
                        }

                        connection_listener_map_[connHandle] = listenerCtx;
                        pending_remote_addresses_[connHandle] = events[i].remoteAddress;
                        pending_tls_flags_[connHandle] = useTls;
                        handle_to_conn_[connHandle] = conn;

                        // Count only connections that fully initialize.  Failed
                        // init closes the fd itself and never reaches
                        // onConnectionClose, so accepting first would permanently
                        // inflate NET/STAT live = accepted - closed.
                        if (!conn->initialize(useTls)) {
                            handle_to_conn_.erase(connHandle);
                            connection_listener_map_.erase(connHandle);
                            pending_remote_addresses_.erase(connHandle);
                            pending_tls_flags_.erase(connHandle);
                        } else {
                            connections_accepted_++;
                        }
                    }
                    catch (const std::exception &e)
                    {
                        g_pILog->WriteString(tprintf(
                            T("GANL: exception accepting handle %llu (%s); dropping the connection.\n"),
                            static_cast<unsigned long long>(connHandle), e.what()));
                        accept_cleanup_contained(connHandle);
                    }
                    catch (...)
                    {
                        g_pILog->WriteString(tprintf(
                            T("GANL: unknown exception accepting handle %llu; dropping the connection.\n"),
                            static_cast<unsigned long long>(connHandle)));
                        accept_cleanup_contained(connHandle);
                    }
                }
                continue;
            }
            else if (events[i].connection != ganl::InvalidConnectionHandle) {
                std::shared_ptr<ganl::ConnectionBase> conn = nullptr;
                auto it = handle_to_conn_.find(events[i].connection);
                if (it != handle_to_conn_.end()) {
                    conn = it->second; // Get the shared_ptr
                }
                if (conn) {
                    // Event context should be the ConnectionBase* itself
                    if (events[i].context == conn.get()) {
                        // Exception barrier (#794).  A throw from the per-
                        // connection I/O path (IoBuffer accounting throws
                        // out_of_range, ensureWritable's resize throws
                        // bad_alloc, ...) must be contained to this connection,
                        // not abort the whole server.  Unlike send_data, it IS
                        // safe to close here: conn is a local shared_ptr that
                        // outlives close(), and we touch neither conn nor
                        // events[i] afterward.
                        try {
                            conn->handleNetworkEvent(events[i]);
                        } catch (const std::exception& e) {
                            g_pILog->WriteString(tprintf(
                                T("GANL: exception in event handler for handle %llu (%s); closing.\n"),
                                static_cast<unsigned long long>(events[i].connection), e.what()));
                            close_contained(conn, static_cast<unsigned long long>(events[i].connection));
                        } catch (...) {
                            g_pILog->WriteString(tprintf(
                                T("GANL: unknown exception in event handler for handle %llu; closing.\n"),
                                static_cast<unsigned long long>(events[i].connection)));
                            close_contained(conn, static_cast<unsigned long long>(events[i].connection));
                        }
                    }
                    else {
                        g_pILog->WriteString(tprintf(T("GANL: Mismatched context for event on handle %llu\n"),
                            static_cast<unsigned long long>(events[i].connection)));
                    }
                }
            }
            else if (events[i].listener != ganl::InvalidListenerHandle
                  && events[i].type == ganl::IoEventType::Error)
            {
                // A listener experienced an error (e.g., failed accept).
                // The network engines re-arm the listener internally, so
                // we just log the event for diagnostics.
                //
                int port = 0;
                bool isSsl = false;
                auto ctxIt = listener_contexts_.find(events[i].listener);
                if (ctxIt != listener_contexts_.end()) {
                    port = ctxIt->second.port;
                    isSsl = ctxIt->second.is_ssl;
                }

                STARTLOG(LOG_NET, "NET", "LERR");
                g_pILog->WriteString(tprintf(T("Listener error on %sport %d (handle %llu): error %d"),
                    isSsl ? T("SSL ") : T(""),
                    port,
                    static_cast<unsigned long long>(events[i].listener),
                    events[i].error));
                ENDLOG;
            }
        }

        // ---------------------------------------------------------------
        // Deferred signal processing — safe context, not a signal handler.
        // ---------------------------------------------------------------

#if defined(HAVE_WORKING_FORK)
        // SIGUSR1 → @restart
        //
        if (g_restart_flag)
        {
            g_restart_flag = 0;
            bool bCan = false;
            g_pIGameEngine->GetBCanRestart(&bCan);
            if (bCan)
            {
                STARTLOG(LOG_ALWAYS, T("SIG"), T("CATCH"));
                g_pILog->log_text(T("Caught signal SIGUSR1 — restarting."));
                ENDLOG;
                drv_DoRestart(GOD, GOD, GOD, 0, 0);
            }
            else
            {
                STARTLOG(LOG_ALWAYS, T("SIG"), T("CATCH"));
                g_pILog->log_text(T("Caught signal SIGUSR1 — ignored (server not ready)."));
                ENDLOG;
            }
        }

        // SIGHUP → database checkpoint
        //
        if (g_dump_flag)
        {
            g_dump_flag = 0;
            STARTLOG(LOG_ALWAYS, T("SIG"), T("CATCH"));
            g_pILog->log_text(T("Caught signal SIGHUP — database checkpoint."));
            ENDLOG;
            g_pIGameEngine->DumpDatabase();
        }

        // SIGCHLD → reap children
        //
        if (g_sigchld_flag)
        {
            g_sigchld_flag = 0;
            if (g_pIPlatform)
            {
                int reapPid = 0, exitStatus = 0;
                bool signaled = false;
                while (MUX_SUCCEEDED(g_pIPlatform->ReapChild(&reapPid, &exitStatus, &signaled))
                       && reapPid > 0)
                {
#ifdef STUB_SLAVE
                    if (reapPid == stubslave_pid)
                    {
                        stubslave_pid = 0;
                        STARTLOG(LOG_ALWAYS, "NET", "STUB");
                        g_pILog->WriteString(tprintf(T("Stub slave exited (status %d, signaled=%d)." ENDLINE),
                            exitStatus, signaled ? 1 : 0));
                        ENDLOG;
                        continue;
                    }
#endif // STUB_SLAVE
                    // #1136: report EVERY reaped child, not just the last.
                    //
                    // This loop drains all pending children, but the old code
                    // funnelled each one through a single sig_atomic_t slot,
                    // so when a slave and the dump child exited in the same
                    // batch whichever was reaped last won and the other was
                    // silently dropped.  Paired with DumpChildExited's pid
                    // guard, a dropped dump-child exit leaves mudstate.dumping
                    // stuck true forever: no further dump ever starts and the
                    // shutdown dump spins in its 1s wait loop.
                    //
                    // We are already in the main loop here (not a signal
                    // handler), so the COM call is safe to make inline and the
                    // slot is unnecessary.  DumpChildExited returns MUX_S_FALSE
                    // when the pid is not the dump child, which also restores
                    // the Unknown-child diagnostic below — it was unreachable
                    // whenever fork_dump was on.
                    //
                    if (  g_dc.fork_dump
                       && nullptr != g_pIGameEngine
                       && MUX_S_FALSE != g_pIGameEngine->DumpChildExited(reapPid))
                    {
                        continue;
                    }
                    STARTLOG(LOG_PROBLEMS, "SIG", "DEBUG");
                    g_pILog->WriteString(tprintf(T("Unknown child=%d, status=%d" ENDLINE),
                        reapPid, exitStatus));
                    ENDLOG;
                }
            }
        }
#endif // HAVE_WORKING_FORK

        // Process TinyMUX Tasks (Timers, Idle, Quotas, etc.)
        process_tinyMUX_tasks();

    } // end while (!g_shutdown_flag)

    // Shutdown broadcast — deferred from signal handler to safe context.
    //
    int signum = g_shutdown_signal;
    if (0 != signum)
    {
        log_signal(signum);
        raw_broadcast(0, M_("GAME: Caught signal %s, exiting."), signal_desc(signum));
        if ('\0' != g_dc.crash_msg[0])
        {
            raw_broadcast(0, T("GAME: %s"), g_dc.crash_msg);
        }
    }

#if defined(_WIN32)
    SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE);
#endif

    g_pILog->WriteString(T("GANL: Exiting main loop.\n"));
}

// Count the process's open file descriptors via /proc/self/fd (Linux only).
// Returns -1 where unavailable.  Used solely by the NET/STAT accounting log.
static long count_open_fds()
{
#if defined(__linux__)
    DIR* dir = opendir("/proc/self/fd");
    if (nullptr == dir)
    {
        return -1;
    }
    long n = 0;
    while (nullptr != readdir(dir))
    {
        n++;
    }
    closedir(dir);
    // Discard ".", ".." and the fd opendir() itself holds open.
    return (n >= 3) ? (n - 3) : n;
#else
    return -1;
#endif
}

// Emit a rate-limited NET/STAT line triangulating where sockets accumulate:
// logical DESCs vs. the adapter's connection maps vs. the OS fd count, plus
// cumulative accept/close churn.  Divergence localizes the leaking layer:
//   osfds >> conn_map   -> fds leaked below the engine (unclosed sockets)
//   conn_map >> descs   -> engine connections never reaped into DESCs
//   accepted-closed >> descs -> close callback not firing
void GanlAdapter::log_socket_stats(bool force)
{
    static CLinearTimeAbsolute lta_last;
    static bool primed = false;

    CLinearTimeAbsolute ltaNow;
    ltaNow.GetUTC();
    if (!force && primed)
    {
        CLinearTimeDelta ltd = ltaNow - lta_last;
        if (ltd.ReturnSeconds() < 60)   // at most once per minute
        {
            return;
        }
    }
    lta_last = ltaNow;
    primed = true;

    const long osfds = count_open_fds();
    const long long live =
        static_cast<long long>(connections_accepted_)
      - static_cast<long long>(connections_closed_);

    STARTLOG(LOG_NET, "NET", "STAT");
    g_pILog->WriteString(tprintf(
        T("sockets descs=%zu conn_map=%zu desc_map=%zu accepted=%llu closed=%llu live=%lld osfds=%ld"),
        g_descriptors_list.size(),
        handle_to_conn_.size(),
        handle_to_desc_.size(),
        static_cast<unsigned long long>(connections_accepted_),
        static_cast<unsigned long long>(connections_closed_),
        live,
        osfds));
    ENDLOG;
}

// Helper to run periodic TinyMUX tasks (quotas, scheduler, output flush).
void GanlAdapter::process_tinyMUX_tasks() {
    CLinearTimeAbsolute ltaNow;
    ltaNow.GetUTC();

    // Update command quotas (same as shovechars timeslice logic).
    g_pIGameEngine->UpdateQuotas(ltaLastSlice_, ltaNow);
    ltaLastSlice_ = ltaNow;

    // Finalize TLS connections that have completed their handshake.
    // We deferred welcome_user() until the connection reaches Running state
    // so that output doesn't get stuck in GANL's applicationOutput_ buffer.
    if (!pending_finalizations_.empty()) {
        std::vector<PendingFinalization> ready;
        auto it = pending_finalizations_.begin();
        while (it != pending_finalizations_.end()) {
            auto connIt = handle_to_conn_.find(it->handle);
            if (connIt != handle_to_conn_.end() && connIt->second &&
                connIt->second->getState() == ganl::ConnectionState::Running) {
                ready.push_back(*it);
                it = pending_finalizations_.erase(it);
            } else if (connIt == handle_to_conn_.end()) {
                // Connection was closed before TLS completed
                it = pending_finalizations_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& pf : ready) {
            DESC* d = get_desc(pf.handle);
            if (d) {
                // Defer protocol detection to onDataReceived so that
                // telnet negotiation bytes don't corrupt a wss:// handshake.
                // Refresh last_time so the proto-detect grace window starts
                // after the TLS handshake, not at accept (#1074).
                //
                d->flags |= DS_NEED_PROTO;
                d->last_time.GetUTC();
                if (pf.isTls)
                {
                    d->flags |= DS_TLS;
                }
            }
        }
    }

    // #1074: Plain (and post-TLS) connections hold DS_NEED_PROTO until the
    // first client byte so we can tell telnet from WebSocket.  Classic MUD
    // clients wait for the server to speak first and never send that byte,
    // so the welcome banner never arrives.  After a short grace period with
    // no data, assume telnet and finalize.  Real WebSocket clients send the
    // HTTP upgrade promptly; the window is intentionally short.
    //
    {
        const CLinearTimeDelta protoGrace = ProtoDetectGrace();
        // Collect first — Finalize may enqueue output; avoid iterator
        // invalidation if a close path ever runs from welcome_user.
        std::vector<DESC*> aged;
        for (DESC* d : g_descriptors_list)
        {
            if (d && (d->flags & DS_NEED_PROTO))
            {
                const CLinearTimeDelta age = ltaNow - d->last_time;
                if (age >= protoGrace)
                {
                    aged.push_back(d);
                }
            }
        }
        for (DESC* d : aged)
        {
            // Re-check: data may have finalized this DESC between collect
            // and now (unlikely in this single-threaded task path, but safe).
            //
            if (!(d->flags & DS_NEED_PROTO))
            {
                continue;
            }
            d->flags &= ~DS_NEED_PROTO;
            const bool isTls = (d->flags & DS_TLS) != 0;
            // Replay any #1800 partial preface into telnet after finalize.
            //
            char partial[4];
            const size_t nPartial = d->proto_detect_len;
            if (0 < nPartial && nPartial <= sizeof(partial))
            {
                memcpy(partial, d->proto_detect_buf, nPartial);
            }
            d->proto_detect_len = 0;

            // Exception barrier (#2018).  This is the OTHER route into
            // FinalizeGanlConnection -> welcome_user -> queue_write_LEN,
            // and until now it was the unprotected one.  The route through
            // onDataReceived runs inside handleNetworkEvent, which #2010
            // wrapped; this one runs straight out of run_main_loop, whose
            // only caller is driver.cpp with no handler above it, so a
            // std::bad_alloc from the output queue reached std::terminate.
            //
            // It is the likelier of the two routes, not the exotic one: a
            // classic MUD client waits for the server to speak first and
            // never sends the byte that would take the onDataReceived
            // path, so this is how an ordinary telnet connection is
            // finalized.  Demonstrated by injecting a one-shot bad_alloc
            // in add_to_output_queue -- silent client killed the server,
            // talking client was contained by the #2010 barrier.
            //
            // Contain per connection, as #2010 does: log and drop this
            // descriptor, and let the loop finish the rest.
            //
            try
            {
                FinalizeGanlConnection(*this, d, isTls);
                // Bound the replay by the same guard as the memcpy above:
                // a stale/garbage nPartial must never index past
                // partial[4].
                //
                if (0 < nPartial && nPartial <= sizeof(partial))
                {
                    process_input_helper(d, partial,
                                         static_cast<int>(nPartial));
                }
            }
            catch (const std::exception &e)
            {
                g_pILog->WriteString(tprintf(
                    T("GANL: exception finalizing protocol for handle %llu (%s); closing.\n"),
                    static_cast<unsigned long long>(get_handle(d)), e.what()));
                shutdown_contained(d, static_cast<unsigned long long>(get_handle(d)));
            }
            catch (...)
            {
                g_pILog->WriteString(tprintf(
                    T("GANL: unknown exception finalizing protocol for handle %llu; closing.\n"),
                    static_cast<unsigned long long>(get_handle(d))));
                shutdown_contained(d, static_cast<unsigned long long>(get_handle(d)));
            }
        }
    }

    // #1802: SMTP overall deadline — silent peer must not hold the
    // singleton channel forever ("Another email is already in progress").
    //
    if (email_channel_)
    {
        if (ltaNow >= email_channel_->deadline)
        {
            email_notify_and_cleanup(T("@email: Timed out waiting for mailserver."));
        }
    }

    // Run scheduled tasks (timers, idle checks, @daily, DB checkpoints).
    //
    // #2009: backstop.  CScheduler::RunTasks contains each task individually,
    // and that is the containment that matters -- one bad command dies without
    // dropping the rest of the tick.  But that barrier lives in engine.so
    // while this frame is in netmux, so it cannot cover a throw from the
    // scheduler's own frame (the heap operations around the task record), nor
    // anything crossing the module boundary whose type the per-task arms did
    // not match.  engine.so is built -fvisibility=hidden, so an engine-local
    // exception type has no exported typeinfo here and lands in catch (...).
    //
    try
    {
        g_pIGameEngine->RunTasks(ltaNow);
    }
    catch (const std::exception& e)
    {
        g_pILog->WriteString(tprintf(
            T("GANL: exception escaped the task scheduler (%s); tick abandoned.\n"),
            e.what()));
    }
    catch (...)
    {
        g_pILog->WriteString(tprintf(
            T("GANL: unknown exception escaped the task scheduler; tick abandoned.\n")));
    }

    start_waiting_email();

#if defined(_WIN32)
    // Collect completed reverse DNS lookups from worker threads.
    drain_dns_results();
#endif

    // Flush pending output so queued text reaches clients promptly.
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if (d && !d->output_queue.empty())
        {
            process_output(d, false);
        }
    }

    // A connection which is closing has had its time to send the rest.
    //
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::shared_ptr<ganl::ConnectionBase>> expired;
    for (const auto& entry : handle_to_conn_)
    {
        if (  entry.second
           && entry.second->drainExpired(now))
        {
            expired.push_back(entry.second);
        }
    }
    for (const auto& conn : expired)
    {
        conn->abortDrain();
    }

    // Periodic socket-accounting breadcrumb for fd/socket leak diagnosis.
    log_socket_stats(false);

    g_pILog->Flush();
}


bool GanlAdapter::start_dns_slave() {
#if defined(_WIN32)
    if (!g_dc.use_hostname) {
        return false;
    }

    std::lock_guard<std::mutex> lock(dnsMutex_);
    if (!dnsThreads_.empty()) {
        return true; // Already started.
    }

    dnsShuttingDown_ = false;
    for (int i = 0; i < DNS_THREAD_COUNT; ++i) {
        dnsThreads_.emplace_back(&GanlAdapter::dns_worker_func, this);
    }

    g_pILog->WriteString(tprintf(T("GANL: DNS worker threads started (%d threads).\n"), DNS_THREAD_COUNT));
    return true;
#else
    if (!g_dc.use_hostname || !networkEngine_) {
        return false;
    }

    if (dns_slave_) {
        return true;
    }

    auto channel = std::make_unique<DnsSlaveChannel>();
    ganl::SlaveSpawnOptions options;
    options.executable = "bin/slave";
    options.arguments = {"slave"};
    options.attachToStandardIO = true;
    options.communicationFd = 0;
    options.connectionContext = channel.get();

    ganl::ErrorCode error = 0;
    ganl::ConnectionHandle handle = networkEngine_->spawnSlave(options, error);
    if (handle == ganl::InvalidConnectionHandle) {
        g_pILog->WriteString(tprintf(T("GANL: Failed to spawn DNS slave: %s\n"),
            networkEngine_->getErrorString(error).c_str()));
        return false;
    }

    channel->handle = handle;
    channel->fd = static_cast<int>(handle);
    dns_slave_ = std::move(channel);

    g_pILog->WriteString(T("GANL: DNS slave channel started.\n"));
    return true;
#endif
}

void GanlAdapter::shutdown_dns_slave() {
#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> lock(dnsMutex_);
        if (dnsThreads_.empty()) {
            return;
        }
        dnsShuttingDown_ = true;
        dnsRequests_.clear();
    }
    dnsCv_.notify_all();

    for (auto& t : dnsThreads_) {
        if (t.joinable()) {
            t.join();
        }
    }

    {
        std::lock_guard<std::mutex> lock(dnsMutex_);
        dnsThreads_.clear();
        dnsResults_.clear();
    }

    g_pILog->WriteString(T("GANL: DNS worker threads stopped.\n"));
#else
    if (!dns_slave_) {
        return;
    }

    auto handle = dns_slave_->handle;
    dns_slave_.reset();

    if (networkEngine_ && handle != ganl::InvalidConnectionHandle) {
        networkEngine_->closeConnection(handle);
    }
#endif
}

void GanlAdapter::queue_dns_lookup(const UTF8* numericAddress) {
#if defined(_WIN32)
    if (!g_dc.use_hostname || !numericAddress || *numericAddress == '\0') {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(dnsMutex_);
        if (dnsShuttingDown_ || dnsThreads_.empty()) {
            return;
        }
        // Match the POSIX slave pendingWrites cap (#801 / A8 residual): under
        // a connection flood the request deque would otherwise grow without
        // bound while workers are busy in getnameinfo.
        constexpr size_t kDnsRequestCap = 4096;
        if (dnsRequests_.size() >= kDnsRequestCap) {
            return;
        }
        dnsRequests_.emplace_back(reinterpret_cast<const char*>(numericAddress));
    }
    dnsCv_.notify_one();
#else
    if (!g_dc.use_hostname || !numericAddress || *numericAddress == '\0') {
        return;
    }

    if (!dns_slave_) {
        return;
    }

    // Bound the outbound queue (#801).  pendingWrites grows one entry per
    // accepted connection while the slave's pipe write stays blocked; a wedged
    // slave under a connection flood would otherwise let it grow without limit.
    // Past the cap, drop this lookup -- the connection simply shows its numeric
    // address -- rather than queue unboundedly.
    constexpr size_t kDnsSlavePendingCap = 4096;
    if (dns_slave_->pendingWrites.size() >= kDnsSlavePendingCap) {
        return;
    }

    dns_slave_->pendingWrites.emplace_back(reinterpret_cast<const char*>(numericAddress));
    dns_slave_->pendingWrites.back().push_back('\n');
    bool needShutdown = !flush_dns_slave_writes_locked();

    if (needShutdown) {
        shutdown_dns_slave();
    }
#endif
}

void GanlAdapter::handle_dns_slave_event(const ganl::IoEvent& event) {
#if defined(_WIN32)
    UNUSED_PARAMETER(event);
#else
    if (!dns_slave_ || (event.connection != dns_slave_->handle && event.context != dns_slave_.get())) {
        return;
    }

    bool needShutdown = false;
    switch (event.type) {
    case ganl::IoEventType::Read:
        needShutdown = !process_dns_slave_read_locked();
        break;
    case ganl::IoEventType::Write:
        needShutdown = !process_dns_slave_write_locked();
        break;
    case ganl::IoEventType::Close:
    case ganl::IoEventType::Error:
        needShutdown = true;
        break;
    default:
        break;
    }

    if (needShutdown) {
        shutdown_dns_slave();
    }
#endif
}

bool GanlAdapter::process_dns_slave_read_locked() {
#if defined(_WIN32)
    return true;
#else
    if (!dns_slave_) {
        return false;
    }

    // #1826: EPOLLET requires draining until EAGAIN.  A single short
    // read() consumes the edge while leaving more DNS replies in the
    // socket; without another edge they can sit until some unrelated
    // re-arm.  Match ConnectionBase / SMTP: loop until empty or EOF.
    //
    constexpr size_t kDnsSlaveReadCap = 64 * 1024;
    char buffer[MBUF_SIZE];

    for (;;) {
        ssize_t nbytes = read(dns_slave_->fd, buffer, sizeof(buffer));
        if (nbytes > 0) {
            dns_slave_->readBuffer.append(buffer, static_cast<size_t>(nbytes));

            size_t newlinePos = std::string::npos;
            while ((newlinePos = dns_slave_->readBuffer.find('\n'))
                   != std::string::npos) {
                std::string line = dns_slave_->readBuffer.substr(0, newlinePos);
                dns_slave_->readBuffer.erase(0, newlinePos + 1);

                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }

                if (line.empty()) {
                    continue;
                }

                size_t spacePos = line.find(' ');
                if (spacePos == std::string::npos) {
                    continue;
                }

                std::string numeric = line.substr(0, spacePos);
                std::string hostname = line.substr(spacePos + 1);
                if (!hostname.empty()) {
                    apply_reverse_dns_result(numeric, hostname);
                }
            }

            // Bound reassembly after each append (#801 / #1802 class).
            //
            if (dns_slave_->readBuffer.size() > kDnsSlaveReadCap) {
                g_pILog->WriteString(T(
                    "GANL: DNS slave response exceeded buffer cap; dropping slave.\n"));
                return false;
            }
            continue;
        }

        if (nbytes == 0) {
            g_pILog->WriteString(T("GANL: DNS slave closed its connection.\n"));
            return false;
        }

        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        }

        g_pILog->WriteString(tprintf(T("GANL: DNS slave read error: %s\n"),
            strerror(errno)));
        return false;
    }
#endif
}

bool GanlAdapter::flush_dns_slave_writes_locked() {
#if defined(_WIN32)
    return true;
#else
    if (!dns_slave_) {
        return false;
    }

    while (true) {
        if (dns_slave_->currentWrite.empty()) {
            if (dns_slave_->pendingWrites.empty()) {
                dns_slave_->writeInterest = false;
                return true;
            }
            dns_slave_->currentWrite = std::move(dns_slave_->pendingWrites.front());
            dns_slave_->pendingWrites.pop_front();
        }

        const char* data = dns_slave_->currentWrite.data();
        size_t remaining = dns_slave_->currentWrite.size();
        ssize_t written = mux_write(dns_slave_->fd, data, remaining);
        if (written > 0) {
            dns_slave_->currentWrite.erase(0, static_cast<size_t>(written));
            continue;
        }

        if (written == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!dns_slave_->writeInterest) {
                ganl::ErrorCode error = 0;
                if (networkEngine_->postWrite(dns_slave_->handle, nullptr, 0, dns_slave_.get(), error)) {
                    dns_slave_->writeInterest = true;
                } else {
                    g_pILog->WriteString(tprintf(T("GANL: Failed to request write interest for DNS slave: %s\n"),
                        networkEngine_->getErrorString(error).c_str()));
                    return false;
                }
            }
            return true;
        }

        g_pILog->WriteString(tprintf(T("GANL: DNS slave write error: %s\n"), strerror(errno)));
        return false;
    }
#endif
}

bool GanlAdapter::process_dns_slave_write_locked() {
#if defined(_WIN32)
    return true;
#else
    return flush_dns_slave_writes_locked();
#endif
}

void GanlAdapter::apply_reverse_dns_result(const std::string& numericAddress, const std::string& hostname) {
    UTF8 numericBuffer[MBUF_SIZE];
    UTF8 hostBuffer[MBUF_SIZE];

    std::strncpy(reinterpret_cast<char*>(numericBuffer), numericAddress.c_str(), sizeof(numericBuffer) - 1);
    numericBuffer[sizeof(numericBuffer) - 1] = '\0';
    std::strncpy(reinterpret_cast<char*>(hostBuffer), hostname.c_str(), sizeof(hostBuffer) - 1);
    hostBuffer[sizeof(hostBuffer) - 1] = '\0';

    // Defensively sanitize the hostname before it reaches d->addr, the
    // A_LASTSITE / A_LASTIP attributes, the WHO / site display, and the %s log
    // lines (#801).  The POSIX slave already filters this at the source, but
    // the Windows worker path (dns_worker_func -> getnameinfo) and any
    // alternate resolver reach here without that pass, so enforce the
    // LDH-plus-dot/underscore host charset here too.  Compact in place (the
    // writer never overtakes the reader), and if nothing survives leave the
    // numeric address rather than publishing an empty hostname.
    {
        char* w = reinterpret_cast<char*>(hostBuffer);
        const char* r = reinterpret_cast<const char*>(hostBuffer);
        size_t kept = 0;
        for (; '\0' != *r && kept < 255; ++r) {
            unsigned char c = static_cast<unsigned char>(*r);
            if (  (c >= 'a' && c <= 'z')
               || (c >= 'A' && c <= 'Z')
               || (c >= '0' && c <= '9')
               || '.' == c || '-' == c || '_' == c) {
                *w++ = static_cast<char>(c);
                ++kept;
            }
        }
        *w = '\0';
        if (0 == kept) {
            return;
        }
    }

    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it) {
        DESC* d = *it;
        if (std::strcmp(reinterpret_cast<const char*>(d->addr), reinterpret_cast<const char*>(numericBuffer)) != 0) {
            continue;
        }

        std::strncpy(reinterpret_cast<char*>(d->addr), reinterpret_cast<const char*>(hostBuffer), sizeof(d->addr) - 1);
        d->addr[sizeof(d->addr) - 1] = '\0';

        if (d->player != NOTHING) {
            if (d->username[0]) {
                atr_add_raw(d->player, A_LASTSITE, tprintf(T("%s@%s"), d->username, d->addr));
            } else {
                atr_add_raw(d->player, A_LASTSITE, d->addr);
            }
            atr_add_raw(d->player, A_LASTIP, numericBuffer);
        }
    }
}

#if defined(_WIN32)
void GanlAdapter::dns_worker_func() {
    for (;;) {
        std::string ip;
        {
            std::unique_lock<std::mutex> lock(dnsMutex_);
            dnsCv_.wait(lock, [this]() {
                return dnsShuttingDown_ || !dnsRequests_.empty();
            });

            if (dnsShuttingDown_) {
                return;
            }

            ip = std::move(dnsRequests_.front());
            dnsRequests_.pop_front();
        }

        // Parse the numeric address string into a sockaddr via getaddrinfo
        // with AI_NUMERICHOST (no DNS query, just parsing).
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_NUMERICHOST;

        struct addrinfo* servinfo = nullptr;
        int rv = getaddrinfo(ip.c_str(), nullptr, &hints, &servinfo);
        if (rv != 0 || !servinfo) {
            if (servinfo) {
                freeaddrinfo(servinfo);
            }
            continue;
        }

        // Reverse lookup via getnameinfo.
        char hostbuf[NI_MAXHOST];
        rv = getnameinfo(servinfo->ai_addr, static_cast<socklen_t>(servinfo->ai_addrlen),
                         hostbuf, sizeof(hostbuf), nullptr, 0, 0);
        freeaddrinfo(servinfo);

        if (rv != 0) {
            continue;
        }

        // Only publish if the hostname differs from the numeric address.
        std::string resolved(hostbuf);
        if (resolved == ip) {
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(dnsMutex_);
            // Bound result queue so a stalled main loop cannot let workers
            // grow host RAM without limit (A8 residual, mirror request cap).
            constexpr size_t kDnsResultCap = 4096;
            if (dnsResults_.size() < kDnsResultCap) {
                dnsResults_.emplace_back(std::move(ip), std::move(resolved));
            }
        }
    }
}

void GanlAdapter::drain_dns_results() {
    std::deque<std::pair<std::string, std::string>> local;
    {
        std::lock_guard<std::mutex> lock(dnsMutex_);
        local.swap(dnsResults_);
    }

    for (const auto& result : local) {
        apply_reverse_dns_result(result.first, result.second);
    }
}
#endif


// ---------------------------------------------------------------------------
// Email channel — async SMTP client via GANL event-driven I/O
// ---------------------------------------------------------------------------

bool GanlAdapter::start_email_send(dbref executor, const UTF8* recipient,
                                   const UTF8* subject, const UTF8* encodedBody) {
    if (!networkEngine_) {
        return false;
    }

    if (email_waiting_.size() >= EMAIL_WAITING_MAX) {
        notify(executor, M_("@email: Too many emails are waiting to be sent."));
        return false;
    }

    // ConvertCRLFtoSpace() has one static buffer, and is called again below.
    //
    const std::string mailServer(reinterpret_cast<const char*>(
        ConvertCRLFtoSpace(g_dc.mail_server)));
    if (mailServer.empty()) {
        notify(executor, M_("@email: No mail server configured."));
        return false;
    }

    auto channel = std::make_unique<EmailChannel>();
    channel->executor = executor;
    channel->state    = EmailChannel::State::Connecting;

    // Copy all static-buffer results into stable std::string storage.
    channel->recipientAddr = reinterpret_cast<const char*>(recipient);
    channel->subject       = reinterpret_cast<const char*>(subject);
    channel->encodedBody   = reinterpret_cast<const char*>(encodedBody);
    channel->senderAddr    = reinterpret_cast<const char*>(
        ConvertCRLFtoSpace(g_dc.mail_sendaddr));
    channel->senderName    = reinterpret_cast<const char*>(
        ConvertCRLFtoSpace(g_dc.mail_sendname));
    channel->ehloHost      = reinterpret_cast<const char*>(
        ConvertCRLFtoSpace(g_dc.mail_ehlo));

    email_waiting_.push_back(std::move(channel));
    return true;
}

// Start the next email if none is on its way.  Not called while events are
// processed: the new socket can have the number of the one before it, and
// would get its events.
//
void GanlAdapter::start_waiting_email() {
    if (email_channel_ || email_waiting_.empty() || !networkEngine_) {
        return;
    }

    std::unique_ptr<EmailChannel> channel = std::move(email_waiting_.front());
    email_waiting_.pop_front();
    const std::string server(reinterpret_cast<const char*>(
        ConvertCRLFtoSpace(g_dc.mail_server)));

    // #1802: overall wall-clock budget for the SMTP dialog.
    //
    {
        CLinearTimeAbsolute now;
        now.GetUTC();
        CLinearTimeDelta budget;
        budget.SetSeconds(120);
        channel->deadline = now + budget;
    }

    // #1801: use the platform-neutral outbound-connect path.  POSIX engines
    // already implement initiateConnect; Windows wselect/IOCP now do too.
    // Do not adopt a raw SOCKET through int — Win64 SOCKET is pointer-width.
    //
    ganl::ErrorCode error = 0;
    ganl::ConnectionHandle handle = networkEngine_->initiateConnect(
        server, 25, channel.get(), error);
    if (handle == ganl::InvalidConnectionHandle) {
        // ENOTSUP: engine lacks outbound connect (should not happen once
        // #1801 is complete).  Other errors: DNS/socket/connect failure.
        if (error == ENOTSUP) {
            notify(channel->executor,
                M_("@email: Unable to register socket with network engine."));
        } else {
            notify(channel->executor,
                M_("@email: Unable to connect to mailserver, aborting!"));
        }
        return;
    }

    channel->handle = handle;
    // ConnectionHandle is the native SOCKET/fd on every current engine.
    channel->fd = static_cast<SOCKET>(handle);

    email_channel_ = std::move(channel);
}

// The server stops, or starts again.
//
void GanlAdapter::drop_waiting_email() {
    const auto tell = [](const EmailChannel& mail) {
        notify(mail.executor, tprintf(
            T("@email: The mail to %s may not have been sent."), mail.recipientAddr.c_str()));
    };
    if (email_channel_ && email_channel_->state < EmailChannel::State::SentQuit) {
        tell(*email_channel_);
    }
    shutdown_email_channel();
    for (const auto& waiting : email_waiting_) {
        tell(*waiting);
    }
    email_waiting_.clear();
}

void GanlAdapter::shutdown_email_channel() {
    if (!email_channel_) {
        return;
    }

    auto handle = email_channel_->handle;
    email_channel_.reset();

    if (networkEngine_ && handle != ganl::InvalidConnectionHandle) {
        networkEngine_->closeConnection(handle);
    }
}

void GanlAdapter::handle_email_channel_event(const ganl::IoEvent& event) {
    if (!email_channel_ || (event.connection != email_channel_->handle &&
                            event.context != email_channel_.get())) {
        return;
    }

    bool needCleanup = false;
    const UTF8* errorMsg = nullptr;

    switch (event.type) {
        case ganl::IoEventType::ConnectSuccess:
            // #1801: common outbound-connect success path (all engines).
            email_channel_->state = EmailChannel::State::WaitGreeting;
            if (!email_arm_read_locked()) {
                errorMsg = M_("@email: Unable to register socket with network engine.");
                needCleanup = true;
            }
            break;

        case ganl::IoEventType::ConnectFail:
            errorMsg = M_("@email: Unable to connect to mailserver, aborting!");
            needCleanup = true;
            break;

        case ganl::IoEventType::Write:
            // Legacy path: readiness engines that still signal connect via
            // Write (pre-initiateConnect).  Keep SO_ERROR check for safety.
            if (email_channel_->state == EmailChannel::State::Connecting) {
                int sockerr = 0;
#if defined(WIN32)
                int errlen = sizeof(sockerr);
#else
                socklen_t errlen = sizeof(sockerr);
#endif
                if (getsockopt(email_channel_->fd, SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char*>(&sockerr), &errlen) < 0
                    || sockerr != 0) {
                    errorMsg = M_("@email: Unable to connect to mailserver, aborting!");
                    needCleanup = true;
                } else {
                    email_channel_->state = EmailChannel::State::WaitGreeting;
                    if (!email_arm_read_locked()) {
                        errorMsg = M_("@email: Unable to register socket with network engine.");
                        needCleanup = true;
                    }
                }
            } else {
                if (!flush_email_writes_locked()) {
                    errorMsg = T("@email: Connection to mailserver lost.");
                    needCleanup = true;
                }
            }
            break;

        case ganl::IoEventType::Read:
            if (!process_email_read_event_locked(event)) {
                // Done: clean success path.  Error: cap/write/protocol.
                // Other false: transport read failure.
                //
                if (email_channel_
                    && email_channel_->state != EmailChannel::State::Done) {
                    if (email_channel_->state == EmailChannel::State::Error) {
                        errorMsg = T(
                            "@email: Mailserver protocol or buffer error.");
                    } else {
                        errorMsg = T(
                            "@email: Connection to mailserver lost.");
                    }
                }
                needCleanup = true;
            }
            break;

        case ganl::IoEventType::Close:
        case ganl::IoEventType::Error:
            if (email_channel_->state != EmailChannel::State::Done &&
                email_channel_->state != EmailChannel::State::SentQuit) {
                errorMsg = T("@email: Connection to mailserver lost.");
            }
            needCleanup = true;
            break;

        default:
            break;
        }

    if (needCleanup) {
        if (errorMsg) {
            email_notify_and_cleanup(errorMsg);
        } else {
            shutdown_email_channel();
        }
    }
}

bool GanlAdapter::email_arm_read_locked() {
    if (!email_channel_ || !networkEngine_) {
        return false;
    }
    if (networkEngine_->getIoModelType() != ganl::IoModel::Completion) {
        // Readiness engines re-arm EPOLLIN / wantRead on connect success.
        return true;
    }
    if (email_channel_->readPosted) {
        return true;
    }
    ganl::ErrorCode error = 0;
    if (!networkEngine_->postRead(email_channel_->handle,
                                  email_channel_->ioReadBuf, error)) {
        return false;
    }
    email_channel_->readPosted = true;
    return true;
}

bool GanlAdapter::process_email_read_event_locked(const ganl::IoEvent& event) {
    if (!email_channel_) {
        return false;
    }

    if (networkEngine_
        && networkEngine_->getIoModelType() == ganl::IoModel::Completion
        && event.buffer
        && event.bytesTransferred > 0) {
        // IOCP: data is already in the posted IoBuffer.
        event.buffer->commitWrite(event.bytesTransferred);
        email_channel_->readBuffer.append(
            event.buffer->readPtr(), event.buffer->readableBytes());
        event.buffer->consumeRead(event.buffer->readableBytes());
        email_channel_->readPosted = false;
        if (email_channel_->readBuffer.size() > 64 * 1024) {
            email_channel_->state = EmailChannel::State::Error;
            return false;
        }
        // Drain lines; re-arm for the next completion read.
        // Re-use process_email_read_locked's line parser by not calling
        // SOCKET_READ when buffer already fed (see flag below).
        //
        // Fall through: parse lines from readBuffer only.
        bool ok = process_email_read_locked(/*already_filled=*/true);
        if (ok && email_channel_
            && email_channel_->state != EmailChannel::State::Done
            && email_channel_->state != EmailChannel::State::Error) {
            if (!email_arm_read_locked()) {
                return false;
            }
        }
        return ok;
    }

    return process_email_read_locked(/*already_filled=*/false);
}

bool GanlAdapter::process_email_read_locked(bool already_filled) {
    if (!email_channel_) {
        return false;
    }

    // #1802: match DNS slave discipline — bound reassembly so a peer
    // streaming without newlines cannot grow the process heap unboundedly.
    //
    constexpr size_t kEmailReadCap = 64 * 1024;

    if (!already_filled) {
        // Readiness engines: drain the socket until EAGAIN.
        // Use SOCKET_READ — on Windows mux_read is CRT _read, not recv (#1801).
        //
        for (;;) {
            char buffer[MBUF_SIZE];
            int nbytes = SOCKET_READ(email_channel_->fd, buffer, sizeof(buffer), 0);
            if (nbytes > 0) {
                email_channel_->readBuffer.append(buffer,
                    static_cast<size_t>(nbytes));
                if (email_channel_->readBuffer.size() > kEmailReadCap) {
                    email_channel_->state = EmailChannel::State::Error;
                    return false;
                }
            } else if (nbytes == 0) {
                // Connection closed by remote.
                if (email_channel_->state == EmailChannel::State::SentQuit ||
                    email_channel_->state == EmailChannel::State::Done) {
                    email_channel_->state = EmailChannel::State::Done;
                    return false; // Signal cleanup (not an error)
                }
                return false;
            } else {
                if (SOCKET_LAST_ERROR == SOCKET_EWOULDBLOCK) {
                    break;
                }
                return false;
            }
        }
    }

    // Extract complete lines from the read buffer.  SMTP multi-line
    // responses have '-' at position 3 for continuation lines; only the
    // final line (with ' ' at position 3) is passed to the state machine.
    size_t newlinePos;
    while ((newlinePos = email_channel_->readBuffer.find('\n'))
           != std::string::npos) {
        std::string line = email_channel_->readBuffer.substr(0, newlinePos);
        email_channel_->readBuffer.erase(0, newlinePos + 1);

        // Strip trailing CR.
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }

        if (line.empty()) {
            continue;
        }

        // SMTP multi-line: if char at position 3 is '-', it's a
        // continuation line — skip it and wait for the final line.
        if (line.size() > 3 && line[3] == '-') {
            continue;
        }

        // This is shown to players, and can be anything.
        //
        for (char& ch : line) {
            if (ch < ' ' || '~' < ch) {
                ch = '?';
            }
        }

        email_advance_state_locked(line);

        if (email_channel_->state == EmailChannel::State::Done ||
            email_channel_->state == EmailChannel::State::Error) {
            return false; // Signal cleanup
        }
    }

    // Cap residual partial line as well (#1802).
    //
    if (email_channel_->readBuffer.size() > kEmailReadCap) {
        email_channel_->state = EmailChannel::State::Error;
        return false;
    }

    return true;
}

void GanlAdapter::email_queue_write_locked(const std::string& data) {
    if (!email_channel_) {
        return;
    }

    email_channel_->pendingWrites.push_back(data);
    // #1802: a false flush (EPIPE / postWrite fail) must surface — the
    // prior code discarded it and left the channel wedged.
    //
    if (!flush_email_writes_locked()) {
        email_channel_->state = (EmailChannel::State::SentQuit == email_channel_->state)
                              ? EmailChannel::State::Done
                              : EmailChannel::State::Error;
    }
}

bool GanlAdapter::flush_email_writes_locked() {
    if (!email_channel_) {
        return false;
    }

    while (true) {
        if (email_channel_->currentWrite.empty()) {
            if (email_channel_->pendingWrites.empty()) {
                email_channel_->writeInterest = false;
                return true;
            }
            email_channel_->currentWrite = std::move(
                email_channel_->pendingWrites.front());
            email_channel_->pendingWrites.pop_front();
        }

        const char* data = email_channel_->currentWrite.data();
        size_t remaining = email_channel_->currentWrite.size();
        // SOCKET_WRITE: send() on Windows, mux_write on POSIX (#1801).
        int written = SOCKET_WRITE(email_channel_->fd, data, remaining, 0);
        if (written > 0) {
            email_channel_->currentWrite.erase(
                0, static_cast<size_t>(written));
            continue;
        }

        if (IS_SOCKET_ERROR(written)
            && SOCKET_LAST_ERROR == SOCKET_EWOULDBLOCK) {
            if (!email_channel_->writeInterest) {
                ganl::ErrorCode error = 0;
                if (networkEngine_->postWrite(email_channel_->handle,
                        nullptr, 0, email_channel_.get(), error)) {
                    email_channel_->writeInterest = true;
                } else {
                    return false;
                }
            }
            return true;
        }

        // Write error.
        return false;
    }
}

void GanlAdapter::email_advance_state_locked(const std::string& responseLine) {
    if (!email_channel_ || responseLine.empty()) {
        return;
    }

    char code = responseLine[0];

    switch (email_channel_->state) {
    case EmailChannel::State::WaitGreeting:
        if (code == '2') {
            // Good greeting, send EHLO.
            email_channel_->state = EmailChannel::State::SentEhlo;
            email_queue_write_locked(
                "EHLO " + email_channel_->ehloHost + "\r\n");
        } else {
            // Bad greeting — notify and quit.
            notify(email_channel_->executor,
                tprintf(T("@email: Invalid mailserver greeting (%s)"),
                    responseLine.c_str()));
            email_channel_->state = EmailChannel::State::SentQuit;
            email_queue_write_locked("QUIT\r\n");
        }
        break;

    case EmailChannel::State::SentEhlo:
        if (code != '2') {
            // Warn but continue (matching original behavior).
            notify(email_channel_->executor,
                tprintf(T("@email: Error response on EHLO (%s)"),
                    responseLine.c_str()));
        }
        // Send MAIL FROM.
        email_channel_->state = EmailChannel::State::SentMailFrom;
        email_queue_write_locked(
            "MAIL FROM:<" + email_channel_->senderAddr + ">\r\n");
        break;

    case EmailChannel::State::SentMailFrom:
        if (code != '2') {
            // Warn but continue (matching original behavior).
            notify(email_channel_->executor,
                tprintf(T("@email: Error response on MAIL FROM (%s)"),
                    responseLine.c_str()));
        }
        // Send RCPT TO.
        email_channel_->state = EmailChannel::State::SentRcptTo;
        email_queue_write_locked(
            "RCPT TO:<" + email_channel_->recipientAddr + ">\r\n");
        break;

    case EmailChannel::State::SentRcptTo:
        if (code != '2') {
            // RCPT TO error — abort.
            notify(email_channel_->executor,
                tprintf(T("@email: Error response on RCPT TO (%s)"),
                    responseLine.c_str()));
            email_channel_->state = EmailChannel::State::SentQuit;
            email_queue_write_locked("QUIT\r\n");
        } else {
            email_channel_->state = EmailChannel::State::SentData;
            email_queue_write_locked("DATA\r\n");
        }
        break;

    case EmailChannel::State::SentData:
        if (code != '3') {
            // DATA error — abort.
            notify(email_channel_->executor,
                tprintf(T("@email: Error response on DATA (%s)"),
                    responseLine.c_str()));
            email_channel_->state = EmailChannel::State::SentQuit;
            email_queue_write_locked("QUIT\r\n");
        } else {
            // Send headers + encoded body.
            std::string payload;
            payload += "From: " + email_channel_->senderName +
                       " <" + email_channel_->senderAddr + ">\r\n";
            payload += "To: " + email_channel_->recipientAddr + "\r\n";
            payload += "X-Mailer: TinyMUX ";
            payload += reinterpret_cast<const char*>(g_short_ver);
            payload += "\r\n";
            payload += "MIME-Version: 1.0\r\n";
            payload += "Content-Type: text/plain; charset=utf-8\r\n";
            payload += "Subject: " + email_channel_->subject + "\r\n\r\n";
            payload += email_channel_->encodedBody;
            email_channel_->state = EmailChannel::State::SentBody;
            email_queue_write_locked(payload);
        }
        break;

    case EmailChannel::State::SentBody:
        if (code == '2') {
            // Success — extract message from response (skip "250 ").
            const char* detail = "";
            if (responseLine.size() > 4) {
                detail = responseLine.c_str() + 4;
            }
            notify(email_channel_->executor,
                tprintf(T("@email: Mail sent to %s (%s)"),
                    email_channel_->recipientAddr.c_str(), detail));
        } else {
            notify(email_channel_->executor,
                tprintf(T("@email: Message rejected (%s)"),
                    responseLine.c_str()));
        }
        email_channel_->state = EmailChannel::State::SentQuit;
        email_queue_write_locked("QUIT\r\n");
        break;

    case EmailChannel::State::SentQuit:
        // Any response after QUIT — we're done.
        email_channel_->state = EmailChannel::State::Done;
        break;

    default:
        break;
    }
}

void GanlAdapter::email_notify_and_cleanup(const UTF8* message) {
    dbref executor = NOTHING;
    if (email_channel_) {
        executor = email_channel_->executor;
    }

    if (executor != NOTHING && message) {
        notify(executor, message);
    }

    shutdown_email_channel();
}


// --- Stub Slave Channel ---

void GanlAdapter::attach_stubslave(int readFd, int writeFd, int childPid)
{
#if defined(HAVE_WORKING_FORK) && defined(STUB_SLAVE)
    shutdown_stubslave();

    stubslave_pid = childPid;
    stubslave_channel_ = std::make_unique<StubSlaveChannel>();
    stubslave_channel_->fd = readFd;
    if (writeFd != readFd)
    {
        mux_close(writeFd);
    }

    STARTLOG(LOG_ALWAYS, "NET", "STUB");
    g_pILog->log_text(T("Stub slave attached on fd "));
    g_pILog->log_number(stubslave_channel_->fd);
    g_pILog->log_text(T(" pid "));
    g_pILog->log_number(stubslave_pid);
    ENDLOG;
#else
    UNUSED_PARAMETER(readFd);
    UNUSED_PARAMETER(writeFd);
    UNUSED_PARAMETER(childPid);
#endif
}

#if defined(HAVE_WORKING_FORK) && defined(STUB_SLAVE)

extern QUEUE_INFO Queue_In;
extern QUEUE_INFO Queue_Out;
extern pid_t stubslave_pid;

// Reap a forked child without ever blocking the main thread forever.  A child
// that wedges before exec would otherwise park us in waitpid() with no timeout,
// stalling the entire network loop (idle, no CPU, not accepting).  Poll briefly,
// then force the issue with SIGKILL (guaranteed to terminate a futex-blocked
// process) so a wedged child can never park the server.
static void reap_child_bounded(pid_t pid)
{
    if (pid <= 0)
    {
        return;
    }
    for (int i = 0; i < 50; i++)   // ~5s grace at 100ms
    {
        pid_t r = waitpid(pid, nullptr, WNOHANG);
        if (r == pid || (r == -1 && errno == ECHILD))
        {
            return;
        }
        usleep(100000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, nullptr, 0) == -1 && errno == EINTR)
    {
    }
}

void GanlAdapter::shutdown_stubslave()
{
    if (stubslave_channel_)
    {
        if (stubslave_channel_->fd >= 0)
        {
            ::shutdown(stubslave_channel_->fd, SD_BOTH);
            SOCKET_CLOSE(stubslave_channel_->fd);
        }
        stubslave_channel_.reset();
    }

    if (stubslave_pid > 0)
    {
        reap_child_bounded(stubslave_pid);
    }
    stubslave_pid = 0;
}

MUX_RESULT GanlAdapter::pump_stubslave()
{
    g_debug_cmd = T("< pipepump >");

    if (!stubslave_channel_ || stubslave_channel_->fd < 0)
    {
        return MUX_E_FAIL;
    }

    if (Pipe_IsBroken())
    {
        // #2244: the decoder hit a protocol fault -- a corrupt frame header;
        // see Pipe_DecodeFrames.  A desynced stream never recovers, so name
        // the fault (the line the #2238 farm wedge never got) and stop the
        // stubslave.  Pipe_SendReceive calls here once after the fault
        // precisely so this can run.
        //
        STARTLOG(LOG_ALWAYS, "NET", "STUB");
        g_pILog->log_text(T("Stubslave "));
        g_pILog->log_text(reinterpret_cast<const UTF8 *>(Pipe_BrokenReason()));
        g_pILog->log_text(T(". Stopping the stubslave so the game continues without it."));
        ENDLOG;

        shutdown_stubslave();
        return MUX_E_PROTOCOL;
    }

    int fd = stubslave_channel_->fd;

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    // POLLOUT when the COM queue has bytes *or* a prior short write left a
    // remainder (remainder alone would otherwise block forever on POLLIN).
    if (  0 < Pipe_QueueLength(&Queue_Out)
       || !stubslave_channel_->writeRemainder.empty())
    {
        pfd.events |= POLLOUT;
    }
    pfd.revents = 0;

    // #2238: NEVER poll here without a deadline.  A synchronous stubslave COM
    // call (do_dbck runs one every check_interval, default 600s) parks the
    // entire server in this pump -- no network events, no timers, no dumps,
    // no signal processing, not even @shutdown.  A single desynced frame once
    // left a farm deployment wedged, silent and at zero CPU, for 22 days.
    // Poll in slices so the wait is interruptible and can be given up on.
    //
    static const int STUB_POLL_SLICE_MS = 1000;

    // 60s default: far longer than any healthy COM round-trip (do_dbck's
    // ModuleMaintenance returns in milliseconds), short enough that a wedged
    // channel costs a hiccup rather than the deployment.  TINYMUX_STUB_STALL_MS
    // overrides it -- the regression test drives it down to a few seconds, and
    // it doubles as an operator escape hatch on a genuinely slow module.
    //
    static int64_t nStallLimitMs = -1;
    if (nStallLimitMs < 0)
    {
        nStallLimitMs = 60000;
        const char *pEnv = getenv("TINYMUX_STUB_STALL_MS");
        if (nullptr != pEnv)
        {
            long v = strtol(pEnv, nullptr, 10);
            if (0 < v)
            {
                nStallLimitMs = static_cast<int64_t>(v);
            }
        }
    }

    int found = poll(&pfd, 1, STUB_POLL_SLICE_MS);

    if (0 == found)
    {
        // Nothing happened in this slice.  Only a total absence of progress
        // counts toward the limit; any byte moved below resets it.
        //
        stubslave_channel_->stallMs += STUB_POLL_SLICE_MS;
        if (nStallLimitMs <= stubslave_channel_->stallMs)
        {
            STARTLOG(LOG_ALWAYS, "NET", "STUB");
            g_pILog->log_text(T("Stubslave channel stalled for "));
            g_pILog->log_number(static_cast<int>(nStallLimitMs / 1000));
            g_pILog->log_text(T(" seconds with no progress (queued-out="));
            g_pILog->log_number(static_cast<int>(Pipe_QueueLength(&Queue_Out)));
            g_pILog->log_text(T(" remainder="));
            g_pILog->log_number(static_cast<int>(stubslave_channel_->writeRemainder.size()));
            g_pILog->log_text(T("). Assuming a desynced pipe; stopping the stubslave so the game continues without it."));
            ENDLOG;

            shutdown_stubslave();
            return MUX_E_FAIL;
        }
        return MUX_S_OK;
    }

    if (found < 0)
    {
        int iSocketError = errno;
        if (EBADF == iSocketError)
        {
            g_pILog->log_perror(T("NET"), T("FAIL"), T("checking for activity"), T("poll"));
            struct stat fstatbuf;
            if (fstat(fd, &fstatbuf) < 0)
            {
                shutdown_stubslave();
                return MUX_E_FAIL;
            }
        }
        else if (EINTR != iSocketError)
        {
            g_pILog->log_perror(T("NET"), T("FAIL"), T("checking for activity"), T("poll"));
        }
        return MUX_S_OK;
    }

    if (pfd.revents & (POLLIN | POLLHUP | POLLERR))
    {
        char buf[LBUF_SIZE];
        for (;;)
        {
            int len = mux_read(fd, buf, sizeof(buf));
            if (len < 0)
            {
                int iSocketError = errno;
                if (EAGAIN == iSocketError || EWOULDBLOCK == iSocketError)
                {
                    break;
                }
                shutdown_stubslave();

                STARTLOG(LOG_ALWAYS, "NET", "STUB");
                g_pILog->log_text(T("read() of stubslave failed. Stubslave stopped."));
                ENDLOG;

                return MUX_E_FAIL;
            }
            else if (0 == len)
            {
                // EOF — stubslave closed its end.
                //
                shutdown_stubslave();

                STARTLOG(LOG_ALWAYS, "NET", "STUB");
                g_pILog->log_text(T("Stubslave pipe closed (EOF). Stubslave stopped."));
                ENDLOG;

                return MUX_E_FAIL;
            }
            Pipe_AppendBytes(&Queue_In, len, buf);
            stubslave_channel_->stallMs = 0;   // progress (#2238)
        }
    }

    // Drain Queue_Out to the socketpair.  Pipe_GetBytes dequeues immediately,
    // so any short write or EAGAIN must keep the unwritten tail in
    // writeRemainder — otherwise module IPC frames are silently dropped
    // (child Stub_PipePump already retried short writes for the same reason).
    if (  stubslave_channel_
       && stubslave_channel_->fd >= 0
       && (  !stubslave_channel_->writeRemainder.empty()
          || (pfd.revents & POLLOUT)
          || 0 < Pipe_QueueLength(&Queue_Out)))
    {
        // Refill remainder from the COM queue when empty.
        if (stubslave_channel_->writeRemainder.empty())
        {
            char buf[LBUF_SIZE];
            size_t nWanted = sizeof(buf);
            if (  Pipe_GetBytes(&Queue_Out, &nWanted, buf)
               && 0 < nWanted)
            {
                stubslave_channel_->writeRemainder.assign(buf, nWanted);
            }
        }

        while (!stubslave_channel_->writeRemainder.empty())
        {
            const char *p = stubslave_channel_->writeRemainder.data();
            size_t n = stubslave_channel_->writeRemainder.size();
            int len = mux_write(stubslave_channel_->fd, p, n);
            if (len > 0)
            {
                stubslave_channel_->writeRemainder.erase(0, static_cast<size_t>(len));
                stubslave_channel_->stallMs = 0;   // progress (#2238)
                continue;
            }
            if (len < 0)
            {
                int iSocketError = errno;
                if (EAGAIN == iSocketError || EWOULDBLOCK == iSocketError)
                {
                    // Keep remainder; next pump / POLLOUT will retry.
                    break;
                }
                shutdown_stubslave();

                STARTLOG(LOG_ALWAYS, "NET", "STUB");
                g_pILog->log_text(T("write() of stubslave failed. Stubslave stopped."));
                ENDLOG;

                return MUX_E_FAIL;
            }
            // len == 0 — treat as transient; retry later.
            break;
        }
    }
    return MUX_S_OK;
}

#endif // HAVE_WORKING_FORK && STUB_SLAVE


// How much output may wait in the buffer of a connection (#794).
//
static size_t output_backlog_limit()
{
    const size_t perFlush = (g_dc.output_limit > 0)
        ? static_cast<size_t>(g_dc.output_limit)
        : static_cast<size_t>(2 * LBUF_SIZE);
    return std::max<size_t>(perFlush * 16, static_cast<size_t>(1) << 20);
}

bool GanlAdapter::has_output_room(DESC* d, size_t len)
{
    // After @restart, there is text before there is a connection to send it to.
    //
    const std::shared_ptr<ganl::ConnectionBase> conn = get_connection(d);
    if (!conn)
    {
        return false;
    }

    // Without output_limit the queue has no limit either, so do not leave
    // anything there.  send_data() drops what does not fit.
    //
    return g_dc.output_limit <= 0
        || 0 == conn->pendingOutputBytes()
        || conn->pendingOutputBytes() + len <= output_backlog_limit();
}

void GanlAdapter::send_data(DESC* d, const char* data, size_t len) {
    if (!d) return;
    std::shared_ptr<ganl::ConnectionBase> conn = get_connection(d);
    if (!conn) {
        return;
    }

    // Hard backstop against a re-entrant destructor (#802): if this connection
    // is in destructor-driven teardown, sendDataToClient() below is a virtual
    // call on a half-destroyed object (pure-virtual call / UB).  In the current
    // ownership model get_connection() already returns null during teardown
    // (the map release is what triggers ~ConnectionBase), so this never fires;
    // it future-proofs the chokepoint against an ownership change that keeps the
    // object reachable while it is being destroyed.
    if (conn->isTearingDown()) {
        return;
    }

    // Output backpressure / high-water mark (#794).  process_output() drains
    // the bounded MUX output_queue straight into GANL's encryptedOutput_,
    // which has no size cap of its own.  A client that stops reading (TCP
    // window full) therefore makes that buffer grow without bound until
    // IoBuffer::ensureWritable's resize throws std::bad_alloc — and with no
    // exception barrier in the dispatch chain that abort takes down the whole
    // server, not just the one connection.
    //
    // Cap the per-connection backlog.  process_output() keeps to it, and leaves
    // the rest in output_queue.  For everybody else, drop this whole
    // write rather than append: output_queue entries are complete lines /
    // complete WebSocket frames, so dropping at this granularity keeps the
    // stream aligned for both telnet and WS, and mirrors the existing MUX
    // output-overflow policy (account it to output_lost).  A genuinely dead
    // client is then reaped by the idle timeout or the next write error.  We
    // must NOT close here: send_data runs inside process_output's
    // output_queue drain loop, and close() synchronously frees d.
    if (conn->pendingOutputBytes() + len > output_backlog_limit()) {
        d->output_lost += len;
        return;
    }

    // Last-resort barrier: a throw from the send path (e.g. bad_alloc under
    // extreme memory pressure) must never propagate to the main loop and abort
    // the server.  We cannot safely close d from here (re-entrant free during
    // process_output), so drop the write and let the idle/write-error paths
    // reap the connection; the high-water mark above keeps memory bounded.
    try {
        conn->sendDataToClient(std::string(data, len));
    } catch (const std::exception& e) {
        d->output_lost += len;
        g_pILog->WriteString(tprintf(T("GANL: send dropped on handle %llu (%s)\n"),
            static_cast<unsigned long long>(get_handle(d)), e.what()));
    } catch (...) {
        d->output_lost += len;
        g_pILog->WriteString(T("GANL: send dropped (unknown exception)\n"));
    }
}

void GanlAdapter::close_connection(DESC* d, ganl::DisconnectReason reason) {
    if (!d) return;
    std::shared_ptr<ganl::ConnectionBase> conn = get_connection(d);
    if (conn) {
        // Once it is closing, the connection takes no more text.
        //
        if (d->player != NOTHING)
        {
            fcache_dump(d, FC_QUIT);
        }
        if (g_descriptors_map.find(d) != g_descriptors_map.end())
        {
            process_output(d, false);
        }
        conn->close(reason);
        // Note: Connection::close() might trigger SessionManager::onConnectionClose
        // which can lead to remove_mapping and free_desc being called.
    }
    else {
        const CLinearTimeAbsolute ltaNow = [&]() {
            CLinearTimeAbsolute tmp; tmp.GetUTC(); return tmp;
        }();
        const int mux_reason = MapGanlReasonToMux(reason);
        const int clamped_reason = ClampMuxReason(mux_reason);

        if (clamped_reason == R_LOGOUT)
        {
            if (d->player != NOTHING)
            {
                HandleConnectedDescriptorPreAnnounce(d, clamped_reason, ltaNow);
                announce_disconnect(d->player, d, disc_messages[clamped_reason]);
            }
            else
            {
                HandleUnconnectedDescriptorClose(d);
            }

            ResetDescriptorForLogout(d);
            return;
        }

        if (d->player != NOTHING)
        {
            HandleConnectedDescriptorPreAnnounce(d, clamped_reason, ltaNow);
            announce_disconnect(d->player, d, disc_messages[clamped_reason]);
        }
        else
        {
            HandleUnconnectedDescriptorClose(d);
        }

        process_output(d, false);
        clearstrings(d);
        freeqs(d);
        if (d->flags & DS_CONNECTED)
        {
            d->flags &= ~DS_CONNECTED;
        }
        drv_CancelTask(Task_ProcessCommand, d, 0);

        // This branch frees a DESC that GANL has no live connection for.
        // Mirror onConnectionClose's teardown so the freed pointer cannot
        // linger anywhere: drop the dbref index, the descriptor list/map,
        // and any stale handle mapping before freeing.  Each step is a
        // no-op when the entry is absent, so this is safe even though the
        // common path (a mapped DESC) goes through conn->close() above.
        if (d->player != NOTHING)
        {
            const auto range = g_dbref_to_descriptors_map.equal_range(d->player);
            for (auto itPlayer = range.first; itPlayer != range.second; ++itPlayer)
            {
                if (itPlayer->second == d)
                {
                    g_dbref_to_descriptors_map.erase(itPlayer);
                    break;
                }
            }
        }
        auto mapIt = g_descriptors_map.find(d);
        if (mapIt != g_descriptors_map.end())
        {
            g_descriptors_list.erase(mapIt->second);
            g_descriptors_map.erase(mapIt);
        }
        remove_mapping(d);

        destroy_desc(d);
        free_desc(d); // Free DESC if GANL doesn't know about it
    }
}

std::string GanlAdapter::get_remote_address(DESC* d) {
    if (!d) return "";
    // Use the stored address in DESC for now
    return reinterpret_cast<const char *>(d->addr);
    // Future:
    // ganl::ConnectionHandle handle = get_handle(d);
    // if (handle != ganl::InvalidConnectionHandle) {
    //     return networkEngine_->getRemoteAddress(handle);
    // }
    // return "";
}

int GanlAdapter::get_socket_descriptor(DESC* d) {
    if (!d) return -1;
    // Return the ConnectionHandle as an int pseudo-descriptor for legacy funcs.
    // Safe because onConnectionOpen refuses any handle outside SOCKET (int on
    // POSIX) range, so the value round-trips without truncation (#790).
    return static_cast<int>(get_handle(d));
}


// --- Mapping Implementation ---
void GanlAdapter::add_mapping(ganl::ConnectionHandle handle, DESC* d, std::shared_ptr<ganl::ConnectionBase> conn) {
    handle_to_desc_[handle] = d;
    desc_to_handle_[d] = handle;
    handle_to_conn_[handle] = conn; // Store the shared_ptr
}

void GanlAdapter::remove_mapping(DESC* d) {
    auto it_dth = desc_to_handle_.find(d);
    if (it_dth != desc_to_handle_.end()) {
        ganl::ConnectionHandle handle = it_dth->second;
        handle_to_desc_.erase(handle);
        handle_to_conn_.erase(handle); // Remove connection pointer
        desc_to_handle_.erase(it_dth); // Use iterator for efficiency
    }
    // else: DESC not in map — may have already been closed and removed.
}

DESC* GanlAdapter::get_desc(ganl::ConnectionHandle handle) {
    auto it = handle_to_desc_.find(handle);
    return (it != handle_to_desc_.end()) ? it->second : nullptr;
}

std::shared_ptr<ganl::ConnectionBase> GanlAdapter::get_connection(DESC* d) {
    auto it_dth = desc_to_handle_.find(d);
    if (it_dth != desc_to_handle_.end()) {
        ganl::ConnectionHandle handle = it_dth->second;
        auto it_htc = handle_to_conn_.find(handle);
        if (it_htc != handle_to_conn_.end()) {
            return it_htc->second; // Return the shared_ptr
        }
    }
    return nullptr; // Return null shared_ptr if not found
}


ganl::ConnectionHandle GanlAdapter::get_handle(DESC* d) {
    auto it = desc_to_handle_.find(d);
    return (it != desc_to_handle_.end()) ? it->second : ganl::InvalidConnectionHandle;
}


// --- DESC Allocation ---
DESC* GanlAdapter::allocate_desc() {
    // Use TinyMUX's pool allocator
    DESC* d = alloc_desc("ganl_connection");
    if (d)
    {
        init_desc(d);
    }
    return d;
}

void GanlAdapter::free_desc2(DESC* d) {
    // Use TinyMUX's pool allocator
    destroy_desc(d);
    free_desc(d);
}


// --- Public Interface Functions ---

void ganl_initialize() {
    if (!g_GanlAdapter.initialize()) {
        // Handle fatal initialization error - perhaps exit?
        exit(1);
    }
}

void ganl_shutdown() {
    g_GanlAdapter.shutdown();
}

void ganl_main_loop() {
    g_GanlAdapter.run_main_loop();
}

void ganl_send_data_str(DESC* d, const UTF8* data) {
    if (data) {
        g_GanlAdapter.send_data(d, reinterpret_cast<const char *>(data), strlen(reinterpret_cast<const char *>(data)));
    }
}

void ganl_close_connection(DESC* d, int reason) {
    if (!d) {
        return;
    }

    // As in 2.12, LOGOUT is the same as QUIT for somebody who has not logged in,
    // and for a site which may not connect again.
    //
    if (  R_LOGOUT == reason
       && (  NOTHING == d->player
          || g_access_list.isForbid(&d->address)))
    {
        reason = R_QUIT;
    }

    if (reason == R_LOGOUT) {
        CLinearTimeAbsolute ltaNow;
        ltaNow.GetUTC();

        if (d->player != NOTHING)
        {
            HandleConnectedDescriptorPreAnnounce(d, R_LOGOUT, ltaNow);
            announce_disconnect(d->player, d, disc_messages[R_LOGOUT]);
        }
        else
        {
            HandleUnconnectedDescriptorClose(d);
        }

        ResetDescriptorForLogout(d);
        return;
    }

    // Map TinyMUX reason to GANL reason
    ganl::DisconnectReason ganl_reason = ganl::DisconnectReason::Unknown;
    switch (reason) {
    case R_QUIT:       ganl_reason = ganl::DisconnectReason::UserQuit; break;
    case R_TIMEOUT:    ganl_reason = ganl::DisconnectReason::Timeout; break;
    case R_BOOT:       ganl_reason = ganl::DisconnectReason::AdminKick; break;
    case R_SOCKDIED:   ganl_reason = ganl::DisconnectReason::NetworkError; break;
    case R_GOING_DOWN: ganl_reason = ganl::DisconnectReason::ServerShutdown; break;
    case R_BADLOGIN:   ganl_reason = ganl::DisconnectReason::LoginFailed; break;
    case R_GAMEDOWN:   ganl_reason = ganl::DisconnectReason::ServerShutdown; break; // Or LoginFailed?
    case R_GAMEFULL:   ganl_reason = ganl::DisconnectReason::GameFull; break;
    case R_RESTART:    ganl_reason = ganl::DisconnectReason::ServerShutdown; break;
    default:           ganl_reason = ganl::DisconnectReason::Unknown; break;
    }
    g_GanlAdapter.close_connection(d, ganl_reason);
}

void ganl_associate_player(DESC* d, dbref player) {
    if (d) {
        d->player = player;
    }
}

void do_startslave(dbref executor, dbref caller, dbref enactor,
                   int eval, int key)
{
    UNUSED_PARAMETER(caller);
    UNUSED_PARAMETER(enactor);
    UNUSED_PARAMETER(eval);
    UNUSED_PARAMETER(key);

    g_GanlAdapter.shutdown_dns_slave();
    if (g_GanlAdapter.start_dns_slave()) {
        notify(executor, M_("DNS slave restarted."));
    } else {
        notify(executor, M_("DNS slave failed to start."));
    }
}
