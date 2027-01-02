#include "autoconf.h"
#include "ganl_adapter.h"
#include "connection.h" // Include ConnectionBase definition
#include "network_types.h"

#include <chrono>
#include <exception>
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
    case CTRL_SHUTDOWN_EVENT:
        mudstate.shutdown_flag = true;
        return TRUE;
    default:
        return FALSE;
    }
}
#endif

extern const UTF8* disc_messages[];
extern const UTF8* disc_reasons[];
extern const UTF8* connect_fail;
void site_mon_send(const SOCKET port, const UTF8* address, DESC* d, const UTF8* msg);
void announce_connect(const dbref player, DESC* d);
UTF8* ConvertCRLFtoSpace(const UTF8* pString);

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
            std::snprintf(reinterpret_cast<char*>(portBuf), sizeof(portBuf), "%u", endpoint.port);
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
            canonicalize_sockaddr(&d->address);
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
        canonicalize_sockaddr(&d->address);
        return true;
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

        if (mudconf.use_hostname && d->addr[0] != '\0')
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

        long anFields[4] = {0, 0, 0, 0};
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
            mux_sprintf(buff, MBUF_SIZE, T("[%u/%s] Logout by "), d->socket, d->addr);
            log_text(buff);
            log_name(d->player);
            mux_sprintf(buff, MBUF_SIZE, T(" <Reason: %s>"), disc_reasons[mux_reason]);
            log_text(buff);
            free_mbuf(buff);
            ENDLOG;
        }
        else
        {
            STARTLOG(LOG_NET | LOG_LOGIN, "NET", "DISC")
            UTF8* buff = alloc_mbuf("ganl_close.LOG.disconn");
            mux_sprintf(buff, MBUF_SIZE, T("[%u/%s] Logout by "), d->socket, d->addr);
            log_text(buff);
            log_name(d->player);
            mux_sprintf(buff, MBUF_SIZE, T(" <Reason: %s>"), disc_reasons[mux_reason]);
            log_text(buff);
            free_mbuf(buff);
            ENDLOG;
            site_mon_send(d->socket, d->addr, d, T("Disconnection"));
        }

        STARTLOG(LOG_ACCOUNTING, "DIS", "ACCT");
        CLinearTimeDelta ltd = ltaNow - d->connected_at;
        const int Seconds = ltd.ReturnSeconds();
        UTF8* accnt = alloc_lbuf("ganl_close.LOG.accnt");
        const auto flags = decode_flags(GOD, &(db[d->player].fs));
        const auto locPlayer = Location(d->player);
        const auto penPlayer = Pennies(d->player);
        const auto PlayerName = PureName(d->player);
        mux_sprintf(accnt, LBUF_SIZE, T("%d %s %d %d %d %d [%s] <%s> %s"),
            d->player, flags, d->command_count, Seconds, locPlayer, penPlayer,
            d->addr, disc_reasons[mux_reason], PlayerName);
        log_text(accnt);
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
        mux_sprintf(buff, MBUF_SIZE, T("[%u/%s] Connection closed, never connected."),
            d->socket, d->addr);
        log_text(buff);
        free_mbuf(buff);
        ENDLOG;
        site_mon_send(d->socket, d->addr, d, T("N/C Connection Closed"));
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
        process_output(d, false);
        clearstrings(d);

        if (d->flags & DS_CONNECTED)
        {
            d->flags &= ~DS_CONNECTED;
        }

        if (d->program_data != nullptr)
        {
            int num = 0;
            const auto range = mudstate.dbref_to_descriptors_map.equal_range(d->player);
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
            const auto range = mudstate.dbref_to_descriptors_map.equal_range(player);
            for (auto it = range.first; it != range.second; ++it)
            {
                if (it->second == d)
                {
                    mudstate.dbref_to_descriptors_map.erase(it);
                    break;
                }
            }
        }

        d->connected_at.GetUTC();
        note_connected_at(d);
        d->retries_left = mudconf.retry_limit;
        d->command_count = 0;
        d->timeout = mudconf.idle_timeout;
        d->player = NOTHING;
        d->username[0] = '\0';
        d->doing[0] = '\0';
        d->quota = mudconf.cmd_quota_max;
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

public:
    GanlTinyMuxSessionManager(GanlAdapter& adapter) : adapter_(adapter) {}
    ~GanlTinyMuxSessionManager() override = default;

    bool initialize() override { /* TODO: Any TinyMUX session init? */ return true; }
    void shutdown() override { /* TODO: Any TinyMUX session cleanup? */ }

    ganl::SessionId onConnectionOpen(ganl::ConnectionHandle handle, const std::string& remoteAddress) override {
        // During @restart, DESCs already exist — just wire up the mappings.
        if (adapter_.restarting_) {
            for (DESC* d : mudstate.descriptors_list) {
                if (d && d->socket == static_cast<int>(handle)) {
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
            Log.tinyprintf(T("GANL: Missing ConnectionBase for handle %llu\n"),
                static_cast<unsigned long long>(handle));
            return ganl::InvalidSessionId;
        }

        DESC* d = adapter_.allocate_desc();
        if (!d) {
            Log.tinyprintf(T("GANL: Failed to allocate DESC for handle %llu\n"),
                static_cast<unsigned long long>(handle));
            return ganl::InvalidSessionId;
        }

        d->socket = static_cast<int>(handle);
        d->flags = 0;
        d->connected_at.GetUTC();
        note_connected_at(d);
        d->last_time = d->connected_at;
        d->retries_left = mudconf.retry_limit;
        d->command_count = 0;
        d->timeout = mudconf.idle_timeout;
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
        d->raw_input_buf = nullptr;
        d->raw_input_at = nullptr;
        d->nOption = 0;
        d->sbOverflow = false;
        d->raw_input_state = NVT_IS_NORMAL;
        d->raw_codepoint_state = CL_PRINT_START_STATE;
        d->raw_codepoint_length = 0;
        d->quota = mudconf.cmd_quota_max;
        d->program_data = nullptr;
        d->ttype = nullptr;
        d->height = 24;
        d->width = 78;
        d->encoding = mudconf.default_charset;
        d->negotiated_encoding = mudconf.default_charset;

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
            std::memset(d->address.sa(), 0, d->address.maxaddrlen());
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

        DebugTotalSockets++;

        UTF8 addrText[MBUF_SIZE];
        addrText[0] = '\0';
        if (haveSockAddr) {
            d->address.ntop(addrText, MBUF_SIZE);
        } else if (d->addr[0] != '\0') {
            std::strncpy(reinterpret_cast<char*>(addrText), reinterpret_cast<const char*>(d->addr), MBUF_SIZE - 1);
            addrText[MBUF_SIZE - 1] = '\0';
        }

        if (haveSockAddr && mudstate.access_list.isForbid(&d->address)) {
            STARTLOG(LOG_NET | LOG_SECURITY, "NET", "SITE");
            UTF8* logBuf = alloc_mbuf("ganl_connection.LOG.badsite");
            mux_sprintf(logBuf, MBUF_SIZE, T("[%u/%s] Connection refused.  (Remote port %d)"),
                d->socket, addrText[0] != '\0' ? addrText : T("UNKNOWN"), d->address.port());
            log_text(logBuf);
            free_mbuf(logBuf);
            ENDLOG;

            UTF8* siteBuffer = alloc_mbuf("ganl_connection.address");
            if (siteBuffer != nullptr)
            {
                d->address.ntop(siteBuffer, MBUF_SIZE);
                site_mon_send(d->socket, siteBuffer, nullptr, T("Connection refused"));
                free_mbuf(siteBuffer);
            }
            fcache_rawdump(static_cast<SOCKET>(d->socket), FC_CONN_SITE);

            DebugTotalSockets--;
            adapter_.free_desc2(d);
            return ganl::InvalidSessionId;
        }

        auto listIt = mudstate.descriptors_list.insert(mudstate.descriptors_list.begin(), d);
        mudstate.descriptors_map.insert(std::make_pair(d, listIt));

#ifdef UNIX_SSL
        d->ss = useTls ? SocketState::SSLAcceptAgain : SocketState::Accepted;
#else
        d->ss = SocketState::Accepted;
#endif

        adapter_.add_mapping(handle, d, conn);

        const unsigned short resolvedPort = haveSockAddr ? d->address.port() : endpoint.port;

        STARTLOG(LOG_NET | LOG_LOGIN, "NET", "CONN");
        Log.tinyprintf(T("[%d/%s] Connection opened (remote port %u)"),
            d->socket,
            addrText[0] != '\0' ? addrText : T("UNKNOWN"),
            static_cast<unsigned int>(resolvedPort));
        ENDLOG;

        // GANL ACPT — suppressed (redundant with NET/CONN log).

        if (useTls) {
            // For TLS connections, defer finalization until the TLS handshake
            // completes and the GANL connection reaches Running state.
            // Sending welcome text before TLS is established causes it to
            // buffer in applicationOutput_ and never get flushed.

            adapter_.pending_finalizations_.push_back({handle, true});
        } else {
            // Non-TLS connections can be finalized immediately.
            FinalizeGanlConnection(adapter_, d, false);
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
            const auto range = mudstate.dbref_to_descriptors_map.equal_range(d->player);
            for (auto it = range.first; it != range.second; ++it)
            {
                DESC* d1 = it->second;
                d1->flags &= ~DS_AUTODARK;
            }
            s_Flags(d->player, FLAG_WORD1, db[d->player].fs.word[FLAG_WORD1] & ~DARK);
        }

        // Feed raw bytes through TinyMUX's existing NVT parser.
        // process_input_helper handles all telnet negotiation, charset
        // detection, and command queuing.
        process_input_helper(d, const_cast<char*>(data.data()),
                             static_cast<int>(data.size()));
    }

    void onConnectionClose(ganl::SessionId sessionId, ganl::DisconnectReason reason) override {
        ganl::ConnectionHandle handle = static_cast<ganl::ConnectionHandle>(sessionId);
        adapter_.connections_closed_++;
        DESC* d = adapter_.get_desc(handle);
        if (!d) {
            //GANL_CONN_DEBUG(handle, "Close notification for unknown/closed session.");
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

        if (d->player != NOTHING) {
            HandleConnectedDescriptorPreAnnounce(d, clamped_reason, ltaNow);
            announce_disconnect(d->player, d, disc_messages[clamped_reason]);
        }
        else {
            HandleUnconnectedDescriptorClose(d);
        }

        // Cleanup TinyMUX resources associated with the DESC.
        // Skip process_output during destructor-driven cleanup
        // (ServerShutdown) — the socket is already closed, and calling
        // send_data here acquires a shared_ptr to the connection being
        // destroyed, causing a re-entrant destructor → pure virtual call.
        //
        // The reason check alone is not sufficient (2.14 #802): it infers
        // destructor-driven teardown from the disconnect reason, but
        // ~ConnectionBase calls cleanupResources(disconnectReason_) with
        // whatever reason the connection happens to carry, so a teardown with
        // any other reason walks straight past it into the hazard described
        // above.
        //
        // Add a liveness check.  handle_to_conn_ owns the shared_ptr, so while
        // the handle is still mapped the map itself holds a reference and the
        // object cannot be mid-destruction; conversely, once the entry is gone
        // the reference that ran ~ConnectionBase was the last one.  Presence in
        // that map is therefore a sound "not tearing down" test, and it needs
        // no new state to be kept in sync.  2.14 added an inTeardown_ flag for
        // this; the map already answers the question here.
        auto itConn = adapter_.handle_to_conn_.find(handle);
        const bool bStillOwned =
            (itConn != adapter_.handle_to_conn_.end() && nullptr != itConn->second);

        if (reason != ganl::DisconnectReason::ServerShutdown && bStillOwned) {
            process_output(d, false);
        }
        clearstrings(d);
        freeqs(d);

        if (d->flags & DS_CONNECTED)
        {
            d->flags &= ~DS_CONNECTED;
        }

        if (d->program_data != nullptr)
        {
            int num = 0;
            const auto range = mudstate.dbref_to_descriptors_map.equal_range(d->player);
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

        scheduler.CancelTask(Task_ProcessCommand, d, 0);

        if (d->player != NOTHING)
        {
            const dbref player = d->player;
            const auto range = mudstate.dbref_to_descriptors_map.equal_range(player);
            for (auto itPlayer = range.first; itPlayer != range.second; ++itPlayer)
            {
                if (itPlayer->second == d)
                {
                    mudstate.dbref_to_descriptors_map.erase(itPlayer);
                    break;
                }
            }
        }

        auto mapIt = mudstate.descriptors_map.find(d);
        if (mapIt != mudstate.descriptors_map.end()) {
            mudstate.descriptors_list.erase(mapIt->second);
            mudstate.descriptors_map.erase(mapIt);
        }

        // Remove mapping FIRST
        adapter_.remove_mapping(d);

        // Free queues, then destroy non-trivial members, then free the DESC.
        freeqs(d);
        adapter_.free_desc2(d);

        DebugTotalSockets--;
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
        for (auto it = mudstate.descriptors_list.begin(); it != mudstate.descriptors_list.end(); ++it) {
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
            mux_sprintf(buff, MBUF_SIZE, T("[%u/%s] %s rejected to "), d->socket, d->addr, logtype);
            log_text(buff);
            free_mbuf(buff);
            if (playerRef != NOTHING) {
                log_name(playerRef);
            } else {
                log_text(user);
            }
            log_text(T(" ("));
            log_text(logreason);
            log_text(T(")"));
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

        const int hostInfo = mudstate.access_list.check(&d->address);

        bool isGuestConnect = false;

        if (string_prefix(user, mudconf.guest_prefix)) {
            if (hostInfo & HI_NOGUEST) {
                return rejectWithMessage(T("CONN"), T("Connect"), T("Guest Site Forbidden"), NOTHING,
                    FC_CONN_REG, mudconf.downmotd_msg, ganl::DisconnectReason::ServerShutdown);
            }

            if (mudconf.control_flags & CF_LOGIN) {
                if (mudconf.number_guests <= 0 || !Good_obj(mudconf.guest_char) || !(mudconf.control_flags & CF_GUEST)) {
                    queue_write(d, T("Guest logins are disabled.\r\n"));
                    cleanupBuffers();
                    return false;
                }

                const UTF8* guestUser = Guest.Create(d);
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
        if (mudconf.max_players < 0) {
            nplayers = mudconf.max_players - 1;
        } else {
            nplayers = 0;
            for (auto it = mudstate.descriptors_list.begin(); it != mudstate.descriptors_list.end(); ++it) {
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

        dbref player = connect_player(user, pass, d->addr, d->username, hostAddress);
        if (player == NOTHING || (!isGuestConnect && Guest.CheckGuest(player))) {
            queue_write(d, connect_fail);
            STARTLOG(LOG_LOGIN | LOG_SECURITY, "CON", "BAD");
            UTF8* buff = alloc_lbuf("ganl_auth.badconnect");
            mux_sprintf(buff, LBUF_SIZE, T("[%u/%s] Failed connect to \xE2\x80\x98%s\xE2\x80\x99"), d->socket, d->addr, user);
            log_text(buff);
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

        const bool loginsEnabled = (mudconf.control_flags & CF_LOGIN) != 0;
        const bool belowCap = (mudconf.max_players < 0) || (nplayers < mudconf.max_players);
        const bool privileged = RealWizRoy(player) || God(player);

        if (!( (loginsEnabled && belowCap) || privileged )) {
            if (!loginsEnabled) {
                return rejectWithMessage(T("CON"), T("Connect"), T("Logins Disabled"), player,
                    FC_CONN_DOWN, mudconf.downmotd_msg, ganl::DisconnectReason::ServerShutdown);
            }
            return rejectWithMessage(T("CON"), T("Connect"), T("Game Full"), player,
                FC_CONN_FULL, mudconf.fullmotd_msg, ganl::DisconnectReason::GameFull);
        }

        if (Guest(player) && (hostInfo & HI_NOGUEST)) {
            return rejectWithMessage(T("CON"), T("Connect"), T("Guest Site Forbidden"), player,
                FC_CONN_SITE, mudconf.downmotd_msg, ganl::DisconnectReason::ServerShutdown);
        }

        STARTLOG(LOG_LOGIN, "CON", "LOGIN");
        UTF8* loginBuff = alloc_mbuf("ganl_auth.login");
        mux_sprintf(loginBuff, MBUF_SIZE, T("[%u/%s] Connected to "), d->socket, d->addr);
        log_text(loginBuff);
        log_name_and_loc(player);
        free_mbuf(loginBuff);
        ENDLOG;

        d->flags |= DS_CONNECTED;
        d->connected_at.GetUTC();
        note_connected_at(d);
        d->player = player;

        const auto range = mudstate.dbref_to_descriptors_map.equal_range(player);
        for (auto it = range.first; it != range.second; ++it) {
            DESC* d2 = it->second;
            if (d2->program_data != nullptr && d->program_data == nullptr) {
                d->program_data = d2->program_data;
            } else if (d2->program_data != nullptr) {
                mux_assert(d->program_data == d2->program_data);
            }
        }

        ganl_associate_player(d, player);

        announce_connect(player, d);

        int numConnections = 0;
        const auto range2 = mudstate.dbref_to_descriptors_map.equal_range(player);
        for (auto it = range2.first; it != range2.second; ++it) {
            numConnections++;
        }

        local_connect(player, 0, numConnections);

        ServerEventsSinkNode* sinkNode = g_pServerEventsSinkListHead;
        while (nullptr != sinkNode) {
            sinkNode->pSink->connect(player, 0, numConnections);
            sinkNode = sinkNode->pNext;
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
        //GANL_CONN_DEBUG(static_cast<ganl::ConnectionHandle>(sessionId), "onAuthenticationSuccess called for Player #" << playerId);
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
        // Simple mapping: Session ID is the Connection Handle
        return static_cast<ganl::ConnectionHandle>(sessionId);
    }

    // --- Address Checks (delegate to TinyMUX) ---
    bool isAddressAllowed(const std::string& address) override {
        // Rework: Need NetworkAddress
        // ganl::NetworkAddress netAddr = ... ; // How to construct from string? Needs helper
        // return !mudstate.access_list.isForbid(&netAddr);
        return true; // Placeholder
    }
    bool isAddressRegistered(const std::string& address) override {
        // Rework needed
        return false; // Placeholder
    }
    bool isAddressForbidden(const std::string& address) override {
        // Rework needed
        return false; // Placeholder
    }
    bool isAddressSuspect(const std::string& address) override {
        // Rework needed
        return false; // Placeholder
    }

    std::string getLastSessionErrorString(ganl::SessionId sessionId) {
        // TODO: Store last error per session if needed
        return "";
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
        Log.tinyprintf(T("GANL %s" ENDLINE), msg);
        Log.Flush();
    });

    Log.WriteString(T("Initializing GANL Adapter...\n"));

    // 1. Create Network Engine
    networkEngine_ = ganl::NetworkEngineFactory::createEngine();
    if (!networkEngine_) {
        Log.WriteString(T("FATAL: Failed to create GANL network engine.\n"));
        return false;
    }
    Log.tinyprintf(T("Using GANL Network Engine: %d\n"), networkEngine_->getIoModelType());


    // 2. Initialize Network Engine
    if (!networkEngine_->initialize()) {
        Log.WriteString(T("FATAL: Failed to initialize GANL network engine.\n"));
        networkEngine_.reset(); // Release the failed engine
        return false;
    }

    // 3. Create Secure Transport (TLS/SSL)
    // TODO: Make transport type configurable?
    secureTransport_ = ganl::SecureTransportFactory::createTransport();
    if (secureTransport_) {
        ganl::TlsConfig tlsConfig;
        tlsConfig.certificateFile = reinterpret_cast<const char *>(mudconf.ssl_certificate_file); // Assuming UTF8 is compatible
        tlsConfig.keyFile = reinterpret_cast<const char *>(mudconf.ssl_certificate_key);
        tlsConfig.password = reinterpret_cast<const char *>(mudconf.ssl_certificate_password);
        // tlsConfig.verifyPeer = false; // Default

        if (!secureTransport_->initialize(tlsConfig)) {
            Log.tinyprintf(T("Warning: Failed to initialize GANL secure transport: %s\n"),
                secureTransport_->getLastTlsErrorString(0).c_str());
            secureTransport_.reset(); // Don't use TLS if init failed
        }
        else {
            Log.WriteString(T("GANL Secure Transport initialized.\n"));
        }
    }
    else {
        Log.WriteString(T("No GANL Secure Transport available or created.\n"));
    }

    // 4. Create Protocol Handler (raw passthrough — TinyMUX handles telnet)
    protocolHandler_ = std::make_unique<RawPassthroughHandler>();

    // 5. Create Session Manager
    sessionManager_ = std::make_unique<GanlTinyMuxSessionManager>(*this);
    if (!sessionManager_->initialize()) {
        Log.WriteString(T("FATAL: Failed to initialize GANL session manager.\n"));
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
    if (mudstate.restarting) {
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
                Log.tinyprintf(T("GANL: Failed to adopt listener fd %d for port %d: %s\n"),
                    fd, port, networkEngine_->getErrorString(error).c_str());
                continue;
            }

            listener_contexts_[handle] = { port, isSsl };
            if (!networkEngine_->startListening(handle, &listener_contexts_[handle], error)) {
                Log.tinyprintf(T("GANL: Failed to start adopted listener fd %d for port %d: %s\n"),
                    fd, port, networkEngine_->getErrorString(error).c_str());
                networkEngine_->closeListener(handle);
                continue;
            }

            if (isSsl) {
                ssl_port_listeners_[port] = handle;
            } else {
                port_listeners_[port] = handle;
            }

            Log.tinyprintf(T("GANL: Adopted listener fd %d for %sport %d\n"),
                fd, isSsl ? "SSL " : "", port);
        }

        // Adopt surviving connection fds from the descriptor list
        // (loaded by load_restart_db into mudstate.descriptors_list).
        //
        // A failed initialize() may close the connection, which removes its
        // entry from the list, so walk a copy.  What could not be adopted is
        // dropped afterwards, or the player would look connected for ever
        // (#1042).
        const std::vector<DESC*> survivors(mudstate.descriptors_list.begin(),
            mudstate.descriptors_list.end());
        std::vector<DESC*> orphans;
        for (DESC* d : survivors) {
            if (!d || d->socket < 0) {
                continue;
            }

            ganl::ConnectionHandle connHandle = networkEngine_->adoptConnection(
                d->socket, nullptr, error);
            if (connHandle == ganl::InvalidConnectionHandle) {
                Log.tinyprintf(T("GANL: Failed to adopt connection fd %d: %s\n"),
                    d->socket, networkEngine_->getErrorString(error).c_str());
                orphans.push_back(d);
                continue;
            }

            auto conn = ganl::ConnectionFactory::createConnection(
                connHandle,
                *networkEngine_,
                nullptr,  // No TLS for surviving connections
                *protocolHandler_,
                *sessionManager_);

            if (!conn) {
                Log.tinyprintf(T("GANL: Failed to create ConnectionBase for adopted fd %d\n"),
                    d->socket);
                networkEngine_->closeConnection(connHandle);
                d->socket = INVALID_SOCKET;
                orphans.push_back(d);
                continue;
            }

            {
                handle_to_conn_[connHandle] = conn;
            }

            // initialize(false) triggers onConnectionOpen via the restart path
            if (!conn->initialize(false)) {
                Log.tinyprintf(T("GANL: Connection initialize failed for adopted fd %llu\n"),
                    static_cast<unsigned long long>(connHandle));
                handle_to_conn_.erase(connHandle);
                orphans.push_back(d);
                continue;
            }

            Log.tinyprintf(T("GANL: Adopted connection fd %d (player %d)\n"),
                d->socket, d->player);
        }
        for (DESC* d : orphans) {
            // It may be gone already, so look for the address only.
            if (mudstate.descriptors_map.find(d) != mudstate.descriptors_map.end()) {
                shutdownsock(d, R_RESTART);
            }
        }

        restarting_ = false;
    } else
#endif // HAVE_WORKING_FORK
    {
        // --- Normal (fresh) start path ---
        for (size_t i = 0; i < mudconf.ports.size(); ++i) {
            int port = mudconf.ports[i];
            std::string host = mudconf.ip_address ? reinterpret_cast<const char *>(mudconf.ip_address) : "";

            ganl::ListenerHandle handle = networkEngine_->createListener(host, port, error);
            if (handle != ganl::InvalidListenerHandle) {
                listener_contexts_[handle] = { port, false };
                if (networkEngine_->startListening(handle, &listener_contexts_[handle], error)) {
                    port_listeners_[port] = handle;
                    Log.tinyprintf(T("GANL listening on %s:%d (Handle: %llu)\n"),
                        host.empty() ? "*" : host.c_str(), port, (unsigned long long)handle);
                }
                else {
                    Log.tinyprintf(T("GANL failed to start listening on port %d: %s\n"),
                        port, networkEngine_->getErrorString(error).c_str());
                    networkEngine_->closeListener(handle);
                }
            }
            else {
                Log.tinyprintf(T("GANL failed to create listener for port %d: %s\n"),
                    port, networkEngine_->getErrorString(error).c_str());
            }
        }

        // Create SSL Listeners
        if (secureTransport_) {
            for (size_t i = 0; i < mudconf.sslPorts.size(); ++i) {
                int port = mudconf.sslPorts[i];
                std::string host = mudconf.ip_address ? reinterpret_cast<const char *>(mudconf.ip_address) : "";

                ganl::ListenerHandle handle = networkEngine_->createListener(host, port, error);
                if (handle != ganl::InvalidListenerHandle) {
                    listener_contexts_[handle] = { port, true };
                    if (networkEngine_->startListening(handle, &listener_contexts_[handle], error)) {
                        ssl_port_listeners_[port] = handle;
                        Log.tinyprintf(T("GANL listening with SSL on %s:%d (Handle: %llu)\n"),
                            host.empty() ? "*" : host.c_str(), port, (unsigned long long)handle);
                    }
                    else {
                        Log.tinyprintf(T("GANL failed to start SSL listening on port %d: %s\n"),
                            port, networkEngine_->getErrorString(error).c_str());
                        networkEngine_->closeListener(handle);
                    }
                }
                else {
                    Log.tinyprintf(T("GANL failed to create SSL listener for port %d: %s\n"),
                        port, networkEngine_->getErrorString(error).c_str());
                }
            }
        }
    }

    // #1803: if any listener was requested but none became active, fail
    // closed so supervisors do not see a "running" process with no accept
    // path.  Partial success (some ports up) remains OK.
    //
    const int nRequestedPlain = static_cast<int>(mudconf.ports.size());
    const int nRequestedSsl = static_cast<int>(mudconf.sslPorts.size());
    const int nRequested = nRequestedPlain + nRequestedSsl;
    if (port_listeners_.empty() && ssl_port_listeners_.empty()) {
        if (0 < nRequested) {
            if (0 < nRequestedSsl && !secureTransport_ && 0 == nRequestedPlain) {
                Log.WriteString(T(
                    "FATAL: TLS-only ports configured but secure transport "
                    "failed to initialize; no listeners started.\n"));
            } else {
                Log.WriteString(T(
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
        Log.WriteString(T("GANL: no listen ports configured.\n"));
    }

    initialized_ = true;
    Log.WriteString(T("GANL Adapter initialized.\n"));
    return true;
}

void GanlAdapter::shutdown() {

    if (!initialized_) return;
    initialized_ = false; // Mark as shutting down immediately

    Log.WriteString(T("Shutting down GANL Adapter...\n"));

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
    for (auto it = mudstate.descriptors_list.begin();
         it != mudstate.descriptors_list.end(); ++it)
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

    Log.WriteString(T("GANL Adapter shut down.\n"));
}

// Undo a partially-completed accept (#2006).  Runs from inside a catch, so
// it must not throw.
//
// Erasing a key that was never inserted is a no-op, so this is correct
// wherever in the accept sequence the throw landed, without having to know.
// The fd close matters: onConnectionClose only runs for a connection that
// opened, so a throw part-way through leaks the descriptor otherwise.
//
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
        Log.tinyprintf(T("GANL: exception cleaning up handle %llu (%s); cleanup abandoned.\n"),
            static_cast<unsigned long long>(handle), e.what());
    }
    catch (...)
    {
        Log.tinyprintf(T("GANL: unknown exception cleaning up handle %llu; cleanup abandoned.\n"),
            static_cast<unsigned long long>(handle));
    }
}

bool GanlAdapter::is_tls_connection(DESC* d)
{
    if (nullptr == d)
    {
        return false;
    }

#ifdef UNIX_SSL
    // Still handshaking: ss has not yet been reset to Accepted.
    //
    if (SocketState::Accepted != d->ss)
    {
        return true;
    }

    // Established: ask the connection itself.  This is the only thing that
    // still knows -- connection_listener_map_ is erased the moment the
    // connection opens (onConnectionOpen), so the listener it arrived on is
    // no longer available to consult.
    //
    const auto conn = get_connection(d);
    if (  conn
       && conn->usesTls())
    {
        return true;
    }
#endif // UNIX_SSL

    return false;
}

// Steps 1-2 of prepare_for_restart(), and nothing else (#2028).
//
// The panic path in signals.cpp needs main_game_ports[] populated before
// dump_restart_db() serialises it, and it needs TLS sessions dropped -- an
// in-process SSL* cannot survive exec, so a TLS descriptor recorded in
// restart.db would leave the successor resuming a session with nothing
// behind it.  Everything after that in the full version is either useless
// on this path or actively unwise there:
//
//   step 3  process_output() for every descriptor, then a 100 ms
//           processEvents() with up to 64 handleNetworkEvent dispatches --
//           output flushing and full protocol handling, allocating, from a
//           handler entered on SIGSEGV.  Skipped.  The cost is that output
//           queued by the step-2 closes is never flushed, so a TLS client
//           may lose the goodbye text; on a panic those bytes may have been
//           built from corrupt state anyway.
//   steps 4-8  clearing maps, detaching fds and shutting the engine down.
//           execl() replaces the process image, so no destructor these
//           guard against ever runs.  Detaching does not affect fd
//           inheritance either: the epoll engine never sets FD_CLOEXEC on
//           connection or listener fds (detach is "fd left open"), so they
//           cross exec regardless.  The DNS slave is not leaked by skipping
//           step 8 either -- the parent end of its socketpair is created
//           FD_CLOEXEC (slave_spawn_posix.cpp), so exec closes it and the
//           slave sees EOF.
//
void GanlAdapter::prepare_for_restart_panic() {
    record_listeners_for_restart();
    close_tls_for_restart();
}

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

void GanlAdapter::close_tls_for_restart() {
    // 2. Close TLS connections — their in-process session state cannot
    //    survive exec.  Non-TLS connections are kept open.
#ifdef UNIX_SSL
    {
        std::vector<DESC*> tls_descs;
        for (DESC* d : mudstate.descriptors_list) {
            // #2032: d->ss only says SSL* mid-handshake, so this used to
            // select nothing once a TLS session was established.
            if (is_tls_connection(d)) {
                tls_descs.push_back(d);
            }
        }
        for (DESC* d : tls_descs) {
            close_connection(d, ganl::DisconnectReason::ServerShutdown);
        }
    }
#endif
}

void GanlAdapter::prepare_for_restart() {
    Log.WriteString(T("GANL: Preparing for @restart...\n"));
    drop_waiting_email();

    // Steps 1-2 are shared with the panic path (#2028).
    prepare_for_restart_panic();

    // 3. Flush output for remaining non-TLS connections.
    for (DESC* d : mudstate.descriptors_list) {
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

    Log.WriteString(T("GANL: Ready for exec.\n"));
}

void GanlAdapter::run_main_loop() {
    Log.WriteString(T("GANL: Entering main loop.\n"));
    Log.Flush();

#if defined(_WIN32)
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
#endif

    if (mudconf.use_hostname) {
        start_dns_slave();
    }

    ltaLastSlice_.GetUTC();

    // Calculate available descriptor limit, reserving 7 for system use
    // (logging, slave pipes, etc.) — same as legacy shovechars().
    //
    unsigned int avail_descriptors;
#if defined(_WIN32)
    if (networkEngine_->getIoModelType() == ganl::IoModel::Completion)
    {
        // FD_SETSIZE limits select() only.  The completion engine does not
        // use it (#1069).
        //
        avail_descriptors = (mudconf.max_players > 0)
            ? static_cast<unsigned int>(mudconf.max_players) + 64u
            : 16384u;
    }
    else
    {
        avail_descriptors = FD_SETSIZE - 7;
    }
#elif defined(HAVE_GETDTABLESIZE)
    avail_descriptors = getdtablesize() - 7;
#else
    avail_descriptors = sysconf(_SC_OPEN_MAX) - 7;
#endif

    while (!mudstate.shutdown_flag) {
        process_signals();
        if (mudstate.shutdown_flag) {
            break;
        }

        int timeout_ms = 100; // Default timeout for processEvents

        // Calculate minimum timeout based on scheduled tasks
        CLinearTimeAbsolute ltaNextTask;
        if (scheduler.WhenNext(&ltaNextTask)) {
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

        if (!email_channel_ && !email_waiting_.empty()) {
            timeout_ms = 0;
        }

        // Process Network Events
        constexpr int MAX_EVENTS_PER_CALL = 64;
        ganl::IoEvent events[MAX_EVENTS_PER_CALL];
        int num_events = networkEngine_->processEvents(timeout_ms, events, MAX_EVENTS_PER_CALL);

        if (num_events < 0) {
            Log.WriteString(T("GANL: Network engine processEvents error. Shutting down.\n"));
            mudstate.shutdown_flag = true;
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
                    if (mudstate.descriptors_list.size() >= avail_descriptors)
                    {
                        STARTLOG(LOG_NET, "NET", "FULL");
                        Log.tinyprintf(T("%.90s"), T("Descriptor limit reached, rejecting connection."));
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

                    // Exception barrier (#2006).  Everything from here to
                    // the end of the accept allocates: createConnection is a
                    // make_shared, the four map insertions allocate nodes
                    // (one copying a std::string), and initialize() reaches
                    // onConnectionOpen -> allocate_desc -> init_desc, whose
                    // std::deque<std::string> construction is not nothrow on
                    // libstdc++.  This is the accept branch of run_main_loop;
                    // #2008's barrier covers the established-connection
                    // branch below and starts after this point, and nothing
                    // above catches either -- so a throw here reached
                    // std::terminate -> abort() -> SIGABRT, which exits
                    // without writing restart.db.
                    //
                    // Demonstrated with a one-shot bad_alloc in init_desc:
                    // the server died on the first connection and stayed
                    // down, no restart.db.  Contain it to the one connection.
                    //
                    // Cleanup mirrors the initialize()-failed path below:
                    // erase whichever of the four maps got populated (erase
                    // of an absent key is a no-op, so it is correct wherever
                    // the throw landed) and close the fd, which is otherwise
                    // leaked because onConnectionClose never runs for a
                    // connection that never opened.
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
                            Log.tinyprintf(T("GANL: Failed to allocate ConnectionBase for handle %llu\n"),
                                static_cast<unsigned long long>(connHandle));
                            networkEngine_->closeConnection(connHandle);
                            continue;
                        }

                        connection_listener_map_[connHandle] = listenerCtx;
                        pending_remote_addresses_[connHandle] = events[i].remoteAddress;
                        pending_tls_flags_[connHandle] = useTls;
                        handle_to_conn_[connHandle] = conn;
                        connections_accepted_++;

                        if (!conn->initialize(useTls)) {
                            handle_to_conn_.erase(connHandle);
                            connection_listener_map_.erase(connHandle);
                            pending_remote_addresses_.erase(connHandle);
                            pending_tls_flags_.erase(connHandle);
                        }
                    }
                    catch (const std::exception &e)
                    {
                        Log.tinyprintf(T("GANL: exception accepting handle %llu (%s); dropping the connection.\n"),
                            static_cast<unsigned long long>(connHandle), e.what());
                        accept_cleanup_contained(connHandle);
                    }
                    catch (...)
                    {
                        Log.tinyprintf(T("GANL: unknown exception accepting handle %llu; dropping the connection.\n"),
                            static_cast<unsigned long long>(connHandle));
                        accept_cleanup_contained(connHandle);
                    }
                }
                continue;
            }
            else if (events[i].connection != ganl::InvalidConnectionHandle) {
                std::shared_ptr<ganl::ConnectionBase> conn = nullptr;
                auto it = handle_to_conn_.find(events[i].connection);
                if (it != handle_to_conn_.end()) {
                    conn = it->second;
                }
                if (conn) {
                    // Event context should be the ConnectionBase* itself
                    if (events[i].context == conn.get()) {
                        // Exception barrier (#2006).  A throw from the per-
                        // connection I/O path (IoBuffer accounting throws
                        // out_of_range, ensureWritable's resize throws
                        // bad_alloc, ...) reaches no catch site between here
                        // and main(), so it becomes std::terminate ->
                        // abort() -> SIGABRT, which signals.cpp exits
                        // without dump_restart_db() -- strictly worse than a
                        // segfault on the same line, which self-heals.
                        // Contain it to this connection instead.  Unlike
                        // send_data, it IS safe to close here: conn is a
                        // local shared_ptr that outlives close(), and we
                        // touch neither conn nor events[i] afterward.
                        //
                        // The close() below is itself wrapped.  2.14 calls it
                        // bare, but the demonstrated trigger for this issue
                        // was a throw from close(), which would then escape
                        // the handler and abort anyway.  A connection left
                        // half-closed is reaped by the idle path; a barrier
                        // that can abort is not a barrier.
                        try {
                            conn->handleNetworkEvent(events[i]);
                        } catch (const std::exception& e) {
                            Log.tinyprintf(T("GANL: exception in event handler for handle %llu (%s); closing.\n"),
                                static_cast<unsigned long long>(events[i].connection), e.what());
                            try {
                                conn->close(ganl::DisconnectReason::NetworkError);
                            } catch (...) { }
                        } catch (...) {
                            Log.tinyprintf(T("GANL: unknown exception in event handler for handle %llu; closing.\n"),
                                static_cast<unsigned long long>(events[i].connection));
                            try {
                                conn->close(ganl::DisconnectReason::NetworkError);
                            } catch (...) { }
                        }
                    }
                    else {
                        Log.tinyprintf(T("GANL: Mismatched context for event on handle %llu\n"),
                            static_cast<unsigned long long>(events[i].connection));
                    }
                }
                else {
                    //GANL_CONN_DEBUG(events[i].connection, "Warning: Event received for untracked/closed connection.");
                }
            }
            // TODO: Handle listener errors? (events[i].listener != InvalidListenerHandle)
        }

        // Process TinyMUX Tasks (Timers, Idle, Quotas, etc.)
        process_tinyMUX_tasks();

    } // end while (!mudstate.shutdown_flag)

#if defined(_WIN32)
    SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE);
#endif

    Log.WriteString(T("GANL: Exiting main loop.\n"));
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
//   osfds >> conn_map        -> fds leaked below the engine (unclosed sockets)
//   conn_map >> descs        -> engine connections never reaped into DESCs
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

    STARTLOG(LOG_NET, "NET", "STAT")
    log_text(tprintf(
        T("sockets descs=%u conn_map=%u desc_map=%u accepted=%u closed=%u live=%d osfds=%d"),
        static_cast<unsigned>(mudstate.descriptors_list.size()),
        static_cast<unsigned>(handle_to_conn_.size()),
        static_cast<unsigned>(handle_to_desc_.size()),
        static_cast<unsigned>(connections_accepted_),
        static_cast<unsigned>(connections_closed_),
        static_cast<int>(live),
        static_cast<int>(osfds)));
    ENDLOG;
}

// Helper to run periodic TinyMUX tasks (quotas, scheduler, output flush).
void GanlAdapter::process_tinyMUX_tasks() {
    CLinearTimeAbsolute ltaNow;
    ltaNow.GetUTC();

    // Update command quotas (same as shovechars timeslice logic).
    //
    // update_quotas() owns ltaLastSlice_: it grants quota only once a whole
    // timeslice has elapsed, and advances ltaLastSlice_ by whole slices so
    // the partial remainder carries into the next call.  This caller used to
    // overwrite it with ltaNow on every pass, discarding that remainder, so
    // a loop that woke more often than once per timeslice never accumulated
    // a full slice and never refilled anyone's quota.  A connection that
    // spent its quota then waited forever, at zero CPU, with its input
    // queued -- the Makesmoke upload stall of #2285, which the one-second
    // connected_at sweep (#2271) made reachable by adding exactly such a
    // wakeup.
    //
    update_quotas(ltaLastSlice_, ltaNow);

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
                FinalizeGanlConnection(*this, d, pf.isTls);
            }
        }
    }

    // The mail server took too long (#1802).
    //
    if (email_channel_) {
        CLinearTimeAbsolute ltaMail;
        ltaMail.GetUTC();
        if (ltaMail >= email_channel_->deadline) {
            email_notify_and_cleanup(T("@email: Timed out waiting for mailserver."));
        }
    }

    // Run scheduled tasks (timers, idle checks, @daily, DB checkpoints).
    //
    // Exception barrier (#2006).  This is the larger of the two unguarded
    // surfaces, and the one the issue's own fault injection actually
    // travels: a failed login reaches close_connection from
    // Task_ProcessCommand -> do_command -> check_connect ->
    // ganl_close_connection, i.e. from a queued command under this call,
    // never through the handleNetworkEvent dispatch in run_main_loop.
    // Everything softcode does -- command parsing, function evaluation,
    // mail, @dump -- runs here, and all of it allocates.  With no catch
    // site between this frame and main(), a throw becomes std::terminate
    // -> abort() -> SIGABRT, and signals.cpp handles SIGABRT by exiting
    // WITHOUT dump_restart_db(), so the game loses everything since the
    // last dump.  A segfault on the same line would have forked, dumped
    // and re-exec'd.
    //
    // What abandoning a tick costs: the tasks that did not run are still
    // queued and run on the next tick, and process_command() resets
    // func_nest_lev / func_invk_ctr / ntfy_nest_lev / lock_nest_lev at the
    // top of every command, so a half-finished command cannot poison the
    // next one's limits.  What it does leak is whatever lbufs the aborted
    // command held -- bounded, once per occurrence, and a far better
    // trade than losing the database.
    try {
        scheduler.RunTasks(ltaNow);
    } catch (const std::exception& e) {
        Log.tinyprintf(T("GANL: exception escaped a scheduled task (%s); tick abandoned.\n"),
            e.what());
    } catch (...) {
        Log.tinyprintf(T("GANL: unknown exception escaped a scheduled task; tick abandoned.\n"));
    }

    start_waiting_email();

#if defined(_WIN32)
    // Collect completed reverse DNS lookups from worker threads.
    drain_dns_results();
#endif

    // Flush pending output so queued text reaches clients promptly.
    for (auto it = mudstate.descriptors_list.begin(); it != mudstate.descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if (d && !d->output_queue.empty())
        {
            process_output(d, false);
        }
    }

    // Periodic socket-accounting breadcrumb for fd/socket leak diagnosis.
    log_socket_stats(false);

    Log.Flush();
}


bool GanlAdapter::start_dns_slave() {
#if defined(_WIN32)
    if (!mudconf.use_hostname) {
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

    Log.tinyprintf(T("GANL: DNS worker threads started (%d threads).\n"), DNS_THREAD_COUNT);
    return true;
#else
    if (!mudconf.use_hostname || !networkEngine_) {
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
        Log.tinyprintf(T("GANL: Failed to spawn DNS slave: %s\n"),
            networkEngine_->getErrorString(error).c_str());
        return false;
    }

    channel->handle = handle;
    channel->fd = static_cast<int>(handle);
    dns_slave_ = std::move(channel);

    Log.WriteString(T("GANL: DNS slave channel started.\n"));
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

    Log.WriteString(T("GANL: DNS worker threads stopped.\n"));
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
    if (!mudconf.use_hostname || !numericAddress || *numericAddress == '\0') {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(dnsMutex_);
        if (dnsShuttingDown_ || dnsThreads_.empty()) {
            return;
        }
        dnsRequests_.emplace_back(reinterpret_cast<const char*>(numericAddress));
    }
    dnsCv_.notify_one();
#else
    if (!mudconf.use_hostname || !numericAddress || *numericAddress == '\0') {
        return;
    }

    if (!dns_slave_) {
        return;
    }

    // If the slave does not read, drop the lookup.  The connection then shows
    // its numeric address (#801).
    //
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
                Log.WriteString(T(
                    "GANL: DNS slave response exceeded buffer cap; dropping slave.\n"));
                return false;
            }
            continue;
        }

        if (nbytes == 0) {
            Log.WriteString(T("GANL: DNS slave closed its connection.\n"));
            return false;
        }

        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        }

        Log.tinyprintf(T("GANL: DNS slave read error: %s\n"),
            strerror(errno));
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
                    Log.tinyprintf(T("GANL: Failed to request write interest for DNS slave: %s\n"),
                        networkEngine_->getErrorString(error).c_str());
                    return false;
                }
            }
            return true;
        }

        Log.tinyprintf(T("GANL: DNS slave write error: %s\n"), strerror(errno));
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

    for (auto it = mudstate.descriptors_list.begin(); it != mudstate.descriptors_list.end(); ++it) {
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
            dnsResults_.emplace_back(std::move(ip), std::move(resolved));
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
        notify(executor, T("@email: Too many emails are waiting to be sent."));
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
        ConvertCRLFtoSpace(mudconf.mail_sendaddr));
    channel->senderName    = reinterpret_cast<const char*>(
        ConvertCRLFtoSpace(mudconf.mail_sendname));
    channel->ehloHost      = reinterpret_cast<const char*>(
        ConvertCRLFtoSpace(mudconf.mail_ehlo));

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
    const dbref executor = channel->executor;

    // DNS resolution (blocking — acceptable for same-box SMTP).
    MUX_ADDRINFO hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags    = AI_ADDRCONFIG;

    UTF8* pMailServer = ConvertCRLFtoSpace(mudconf.mail_server);

    MUX_ADDRINFO* servinfo = nullptr;
    if (0 != mux_getaddrinfo(pMailServer, reinterpret_cast<const UTF8*>("25"),
                             &hints, &servinfo)) {
        notify(executor, tprintf(T("@email: Unable to resolve hostname %s!"),
            pMailServer));
        return;
    }

    // Time for the whole conversation (#1802).
    //
    {
        CLinearTimeAbsolute now;
        now.GetUTC();
        CLinearTimeDelta budget;
        budget.SetSeconds(120);
        channel->deadline = now + budget;
    }

    // Try each address until one connects, or has begun to.
    //
    const UTF8* pError = T("@email: Unable to connect to mailserver, aborting!");
    for (MUX_ADDRINFO* p = servinfo; nullptr != p; p = p->ai_next) {
        SOCKET sockFd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (IS_INVALID_SOCKET(sockFd)) {
            continue;
        }

        // adoptConnection sets non-blocking and registers with the I/O engine.
        ganl::ErrorCode error = 0;
        ganl::ConnectionHandle handle = networkEngine_->adoptConnection(
            static_cast<int>(sockFd), channel.get(), error);
        if (handle == ganl::InvalidConnectionHandle) {
            SOCKET_CLOSE(sockFd);
            pError = T("@email: Unable to register socket with network engine.");
            break;
        }

        // Expect EINPROGRESS (Unix) or WSAEWOULDBLOCK (Windows).
        int rc = connect(sockFd, p->ai_addr, static_cast<socklen_t>(p->ai_addrlen));
        if (rc != 0) {
            int err = SOCKET_LAST_ERROR;
            if (err != SOCKET_EWOULDBLOCK
#if !defined(_WIN32)
                && err != EINPROGRESS
#endif
               ) {
                networkEngine_->closeConnection(handle);
                continue;
            }
        }

        // Register write interest so we get notified when connect() completes
        // (socket becomes writable = connected).
        if (!networkEngine_->postWrite(handle, nullptr, 0, channel.get(), error)) {
            networkEngine_->closeConnection(handle);
            pError = T("@email: Unable to register socket with network engine.");
            break;
        }

        channel->fd     = static_cast<int>(sockFd);
        channel->handle = handle;
        email_channel_  = std::move(channel);
        break;
    }
    mux_freeaddrinfo(servinfo);

    if (!email_channel_) {
        notify(executor, pError);
    }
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
        case ganl::IoEventType::Write:
            if (email_channel_->state == EmailChannel::State::Connecting) {
                // Check if non-blocking connect() succeeded.
                int sockerr = 0;
                socklen_t errlen = sizeof(sockerr);
                if (getsockopt(email_channel_->fd, SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char*>(&sockerr), &errlen) < 0 || sockerr != 0) {
                    errorMsg = T("@email: Unable to connect to mailserver, aborting!");
                    needCleanup = true;
                } else {
                    email_channel_->state = EmailChannel::State::WaitGreeting;
                }
            } else {
                if (!flush_email_writes_locked()) {
                    errorMsg = T("@email: Connection to mailserver lost.");
                    needCleanup = true;
                }
            }
            break;

        case ganl::IoEventType::Read:
            // The greeting can be here before we are told of the connection.
            // It was ignored then, and the email waited for it in vain.
            //
            if (email_channel_->state == EmailChannel::State::Connecting) {
                email_channel_->state = EmailChannel::State::WaitGreeting;
            }
            if (!process_email_read_locked()) {
                // process_email_read_locked handles its own notifications
                // for protocol errors.  A false return with no state
                // transition means a read error.
                if (email_channel_ &&
                    email_channel_->state == EmailChannel::State::Error) {
                    errorMsg = T("@email: Mailserver protocol or buffer error.");
                } else if (email_channel_ &&
                    email_channel_->state != EmailChannel::State::Done) {
                    errorMsg = T("@email: Connection to mailserver lost.");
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

bool GanlAdapter::process_email_read_locked() {
    if (!email_channel_) {
        return false;
    }

    // A server which never ends its line must not fill the memory (#1802).
    //
    constexpr size_t kEmailReadCap = 64 * 1024;

    // Loop reads until EAGAIN (edge-triggered epoll).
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

    return true;
}

void GanlAdapter::email_queue_write_locked(const std::string& data) {
    if (!email_channel_) {
        return;
    }

    email_channel_->pendingWrites.push_back(data);
    // Try to flush immediately; if EAGAIN, postWrite will be called.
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
        int written = SOCKET_WRITE(email_channel_->fd, data, remaining, 0);
        if (written > 0) {
            email_channel_->currentWrite.erase(
                0, static_cast<size_t>(written));
            continue;
        }

        if (written == -1 && SOCKET_LAST_ERROR == SOCKET_EWOULDBLOCK) {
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
            payload += reinterpret_cast<const char*>(mudstate.short_ver);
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

bool GanlAdapter::boot_stubslave()
{
    const char *pFailedFunc = nullptr;
    int sv[2];
    int i;
    int maxfds;

#ifdef HAVE_GETDTABLESIZE
    maxfds = getdtablesize();
#else
    maxfds = sysconf(_SC_OPEN_MAX);
#endif

    shutdown_stubslave();

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
    {
        pFailedFunc = "socketpair() error: ";
        goto failure;
    }

    // Set parent end to nonblocking.
    //
    {
        int flags = fcntl(sv[0], F_GETFL, 0);
        if (flags < 0 || fcntl(sv[0], F_SETFL, flags | O_NONBLOCK) < 0)
        {
            pFailedFunc = "fcntl(O_NONBLOCK) error: ";
            mux_close(sv[0]);
            mux_close(sv[1]);
            goto failure;
        }
    }

    stubslave_pid = fork();
    switch (stubslave_pid)
    {
    case -1:

        pFailedFunc = "fork() error: ";
        mux_close(sv[0]);
        mux_close(sv[1]);
        goto failure;

    case 0:

        // In the forked child the alarm thread does not exist, so the alarm can
        // never fire here.  Only reset the lock-free, async-signal-safe flag.
        // Do NOT call alarm_clock.clear() — it locks a std::mutex that may have
        // been inherited locked across fork(), deadlocking the child before exec
        // (and then parking the parent forever in the waitpid() below).
        alarm_clock.alarmed.store(false);

        // Child.  The following calls to dup2() assume only the minimal
        // dup2() functionality.  That is, the destination descriptor is
        // always available for it, and sv[1] is never that descriptor.
        // It is likely that the standard defined behavior of dup2()
        // would handle the job by itself more directly, but a little
        // extra code is low-cost insurance.
        //
        mux_close(sv[0]);
        if (sv[1] != 0)
        {
            mux_close(0);
            if (dup2(sv[1], 0) == -1)
            {
                _exit(1);
            }
        }
        if (sv[1] != 1)
        {
            mux_close(1);
            if (dup2(sv[1], 1) == -1)
            {
                _exit(1);
            }
        }
        for (i = 3; i < maxfds; i++)
        {
            mux_close(i);
        }
        execlp("bin/stubslave", "stubslave", static_cast<char *>(nullptr));
        _exit(1);
    }
    mux_close(sv[1]);

    stubslave_channel_ = std::make_unique<StubSlaveChannel>();
    stubslave_channel_->fd = sv[0];
    DebugTotalSockets++;

    STARTLOG(LOG_ALWAYS, "NET", "STUB");
    log_text(T("Stub slave started on fd "));
    log_number(stubslave_channel_->fd);
    ENDLOG;
    return true;

failure:

    if (stubslave_pid > 0)
    {
        reap_child_bounded(stubslave_pid);
    }
    stubslave_pid = 0;

    STARTLOG(LOG_ALWAYS, "NET", "STUB");
    log_text(T(pFailedFunc));
    log_number(errno);
    ENDLOG;
    return false;
}

void GanlAdapter::shutdown_stubslave()
{
    if (stubslave_channel_)
    {
        if (stubslave_channel_->fd >= 0)
        {
            ::shutdown(stubslave_channel_->fd, SD_BOTH);
            if (0 == SOCKET_CLOSE(stubslave_channel_->fd))
            {
                DebugTotalSockets--;
            }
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
    mudstate.debug_cmd = T("< pipepump >");

    if (!stubslave_channel_ || stubslave_channel_->fd < 0)
    {
        return MUX_E_FAIL;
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
    // no signal processing, not even @shutdown.  On 2.14 a single desynced
    // frame left a deployment wedged, silent and at zero CPU, for 22 days.
    // Poll in slices so the wait is interruptible and can be given up on.
    //
    static const int STUB_POLL_SLICE_MS = 1000;

    // 60s default: far longer than any healthy COM round-trip, short enough
    // that a wedged channel costs a hiccup rather than the deployment.
    // TINYMUX_STUB_STALL_MS overrides it, as an operator escape hatch on a
    // genuinely slow module and for testing.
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
            log_text(T("Stubslave channel stalled for "));
            log_number(static_cast<int>(nStallLimitMs / 1000));
            log_text(T(" seconds with no progress. Assuming a desynced pipe;"
                       " stopping the stubslave so the game continues without it."));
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
            log_perror(T("NET"), T("FAIL"), T("checking for activity"), T("poll"));
            struct stat fstatbuf;
            if (fstat(fd, &fstatbuf) < 0)
            {
                shutdown_stubslave();
                return MUX_E_FAIL;
            }
        }
        else if (EINTR != iSocketError)
        {
            log_perror(T("NET"), T("FAIL"), T("checking for activity"), T("poll"));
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
                log_text(T("read() of stubslave failed. Stubslave stopped."));
                ENDLOG;

                return MUX_E_FAIL;
            }
            else if (0 == len)
            {
                // EOF — stubslave closed its end.
                //
                shutdown_stubslave();

                STARTLOG(LOG_ALWAYS, "NET", "STUB");
                log_text(T("Stubslave pipe closed (EOF). Stubslave stopped."));
                ENDLOG;

                return MUX_E_FAIL;
            }
            Pipe_AppendBytes(&Queue_In, len, buf);
            stubslave_channel_->stallMs = 0;   // progress (#2238)
        }
    }

    // Drain Queue_Out to the socketpair.  Pipe_GetBytes dequeues immediately,
    // so any short write or EAGAIN must keep the unwritten tail in
    // writeRemainder -- otherwise module IPC frames are silently dropped and
    // the peer desyncs on a truncated frame (#2238).
    //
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
                log_text(T("write() of stubslave failed. Stubslave stopped."));
                ENDLOG;

                return MUX_E_FAIL;
            }
            // len == 0 -- treat as transient; retry later.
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
    const size_t perFlush = (mudconf.output_limit > 0)
        ? static_cast<size_t>(mudconf.output_limit)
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
    return mudconf.output_limit <= 0
        || 0 == conn->pendingOutputBytes()
        || conn->pendingOutputBytes() + len <= output_backlog_limit();
}

void GanlAdapter::send_data(DESC* d, const char* data, size_t len) {
    if (!d) return;
    std::shared_ptr<ganl::ConnectionBase> conn = get_connection(d);
    if (conn) {
        // process_output() keeps to this limit.  For everybody else, and when
        // there is no output_limit, drop the whole line.
        //
        if (  0 != conn->pendingOutputBytes()
           && conn->pendingOutputBytes() + len > output_backlog_limit())
        {
            d->output_lost += len;
            return;
        }

        // Last-resort barrier (#2006).  A throw from the send path (the
        // std::string temporary below, or a bad_alloc from the queue it is
        // appended to) must never propagate to the main loop: there is no
        // catch site above it, so it aborts the server without dumping.
        // We cannot safely close d from here -- send_data runs inside
        // process_output's drain loop and close() synchronously frees d --
        // so drop the write and let the idle/write-error paths reap the
        // connection.
        try {
            // Convert char* to std::string for ConnectionBase interface
            conn->sendDataToClient(std::string(data, len));
        } catch (const std::exception& e) {
            d->output_lost += len;
            Log.tinyprintf(T("GANL: send dropped on handle %llu (%s)\n"),
                static_cast<unsigned long long>(get_handle(d)), e.what());
        } catch (...) {
            d->output_lost += len;
            Log.tinyprintf(T("GANL: send dropped (unknown exception)\n"));
        }
    }
    else {
        //GANL_CONN_DEBUG(d->socket, "Attempted send on unmapped/closed connection.");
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
        if (mudstate.descriptors_map.find(d) != mudstate.descriptors_map.end())
        {
            process_output(d, false);
        }
        conn->close(reason);
        // Note: Connection::close() might trigger SessionManager::onConnectionClose
        // which can lead to remove_mapping and free_desc being called.
    }
    else {
        //GANL_CONN_DEBUG(d->socket, "Attempted close on unmapped/closed connection.");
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
        scheduler.CancelTask(Task_ProcessCommand, d, 0);

        // Nothing may refer to d after this.
        //
        const auto range = mudstate.dbref_to_descriptors_map.equal_range(d->player);
        for (auto itPlayer = range.first; itPlayer != range.second; ++itPlayer)
        {
            if (itPlayer->second == d)
            {
                mudstate.dbref_to_descriptors_map.erase(itPlayer);
                break;
            }
        }
        const auto itDesc = mudstate.descriptors_map.find(d);
        if (itDesc != mudstate.descriptors_map.end())
        {
            mudstate.descriptors_list.erase(itDesc->second);
            mudstate.descriptors_map.erase(itDesc);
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
    // Return the ConnectionHandle cast to int as a pseudo-descriptor
    // This is risky if handles exceed int range, but needed for some legacy funcs.
    return static_cast<int>(get_handle(d));
}


// --- Mapping Implementation ---
void GanlAdapter::add_mapping(ganl::ConnectionHandle handle, DESC* d, std::shared_ptr<ganl::ConnectionBase> conn) {

    handle_to_desc_[handle] = d;
    desc_to_handle_[d] = handle;
    handle_to_conn_[handle] = conn; // Store the shared_ptr
    //GANL_CONN_DEBUG(handle, "Mapped Handle <-> DESC " << d << " and Connection " << conn.get());
}

void GanlAdapter::remove_mapping(DESC* d) {

    auto it_dth = desc_to_handle_.find(d);
    if (it_dth != desc_to_handle_.end()) {
        ganl::ConnectionHandle handle = it_dth->second;
        handle_to_desc_.erase(handle);
        handle_to_conn_.erase(handle); // Remove connection pointer
        desc_to_handle_.erase(it_dth); // Use iterator for efficiency
        //GANL_CONN_DEBUG(handle, "Unmapped Handle <-> DESC " << d);
    }
    else {
        // Attempting to remove DESC not in map (might happen if already closed)
        //GANL_CONN_DEBUG(0, "Warning: Attempted remove_mapping for unknown DESC " << d);
    }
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
          || mudstate.access_list.isForbid(&d->address)))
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
        notify(executor, T("DNS slave restarted."));
    } else {
        notify(executor, T("DNS slave failed to start."));
    }
}
