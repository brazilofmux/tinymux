#pragma once
#ifndef GANL_ADAPTER_H
#define GANL_ADAPTER_H

#include "autoconf.h"
#include "config.h"
#include "externs.h"

#ifdef notify_all
#undef notify_all
#endif

// Include necessary GANL headers
#include "network_engine_factory.h"
#include "secure_transport_factory.h"
#include "protocol_handler.h"
#include "session_manager.h"
#include "connection.h"
#include "io_buffer.h"

#include <condition_variable>
#include <memory>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Forward declare TinyMUX DESC if not fully included via externs.h
struct descriptor_data;
using DESC = struct descriptor_data;

namespace ganl {
    // Forward declarations for GANL classes used
    class NetworkEngine;
    class SecureTransport;
    class ConnectionBase;
}

class GanlTinyMuxSessionManager;
class RawPassthroughHandler;

class GanlAdapter {
public:
    GanlAdapter();
    ~GanlAdapter();

    // --- Initialization/Shutdown ---
    bool initialize();
    void shutdown();
    void prepare_for_restart();

    // The first two steps of prepare_for_restart(), callable on their own so
    // do_restart() can dump restart.db while the game is still whole (#2043).
    // Both are idempotent, so prepare_for_restart() re-running them is safe.
    void record_listeners_for_restart();
    void close_tls_for_restart();
    void run_main_loop();

    // Undo a partially-completed accept after a throw (#2018).  Cannot
    // itself throw: it runs from inside a catch, and a barrier whose
    // recovery can abort is not a barrier.
    void accept_cleanup_contained(ganl::ConnectionHandle handle);

    bool restarting_{false};

    // --- TinyMUX Interface ---
    void send_data(DESC* d, const char* data, size_t len);
    bool has_output_room(DESC* d, size_t len);
    void close_connection(DESC* d, ganl::DisconnectReason reason);
    std::string get_remote_address(DESC* d);
    int get_socket_descriptor(DESC* d); // For legacy functions needing descriptor num

    // --- Mapping ---
    void add_mapping(ganl::ConnectionHandle handle, DESC* d, std::shared_ptr<ganl::ConnectionBase> conn);
    void remove_mapping(DESC* d);
    DESC* get_desc(ganl::ConnectionHandle handle);
    std::shared_ptr<ganl::ConnectionBase> get_connection(DESC* d);
    ganl::ConnectionHandle get_handle(DESC* d);

    // --- Accessors for Callbacks ---
    ganl::NetworkEngine* get_engine() { return networkEngine_.get(); }
    DESC* allocate_desc();
    void free_desc2(DESC* d);

    std::unique_ptr<ganl::NetworkEngine> networkEngine_;
    std::unique_ptr<ganl::SecureTransport> secureTransport_;
    std::unique_ptr<ganl::ProtocolHandler> protocolHandler_;
    std::unique_ptr<ganl::SessionManager> sessionManager_;

    bool initialized_ = false;
    // No mutex needed — single-threaded server. The previous mutex_
    // caused deadlocks when shared_ptr destructors re-entered adapter
    // methods during prepare_for_restart().

    // Mappings
    std::map<ganl::ConnectionHandle, DESC*> handle_to_desc_;
    std::map<DESC*, ganl::ConnectionHandle> desc_to_handle_;
    std::map<ganl::ConnectionHandle, std::shared_ptr<ganl::ConnectionBase>> handle_to_conn_;

    // Socket-accounting instrumentation for fd/socket leak diagnosis.  Cumulative
    // counts of connections accepted and closed; a periodic NET/STAT log
    // (log_socket_stats) triangulates DESCs vs. these maps vs. OS fds to localize
    // which layer is leaking.
    uint64_t connections_accepted_ = 0;
    uint64_t connections_closed_   = 0;
    void log_socket_stats(bool force);

    // Listener Handles (Port -> ListenerHandle)
    std::map<int, ganl::ListenerHandle> port_listeners_;
    std::map<int, ganl::ListenerHandle> ssl_port_listeners_;

    // Store listener context pointers (ListenerHandle -> PortInfo)
    struct ListenerContext {
        int port;
        bool is_ssl;
    };
    std::map<ganl::ListenerHandle, ListenerContext> listener_contexts_;

    // Track which listener accepted a given connection so we can determine TLS state.
    std::map<ganl::ConnectionHandle, ListenerContext> connection_listener_map_;

    // Preserve the raw remote address provided by the engine for descriptor hydration.
    std::map<ganl::ConnectionHandle, ganl::NetworkAddress> pending_remote_addresses_;

    // Track the transport type requested for a pending connection (used during onConnectionOpen).
    std::map<ganl::ConnectionHandle, bool> pending_tls_flags_;

    struct DnsSlaveChannel {
        ganl::ConnectionHandle handle{ganl::InvalidConnectionHandle};
        int fd{-1};
        std::deque<std::string> pendingWrites;
        std::string currentWrite;
        std::string readBuffer;
        bool writeInterest{false};
    };
    std::unique_ptr<DnsSlaveChannel> dns_slave_;

#if defined(_WIN32)
    // Windows DNS thread pool for reverse lookups.
    static constexpr int DNS_THREAD_COUNT = 3;
    std::vector<std::thread> dnsThreads_;
    std::mutex dnsMutex_;
    std::condition_variable dnsCv_;
    std::deque<std::string> dnsRequests_;
    std::deque<std::pair<std::string, std::string>> dnsResults_;
    bool dnsShuttingDown_{false};

    void dns_worker_func();
    void drain_dns_results();
#endif

    bool start_dns_slave();
    void shutdown_dns_slave();
    void queue_dns_lookup(const UTF8* numericAddress);
    void handle_dns_slave_event(const ganl::IoEvent& event);
    bool process_dns_slave_read_locked();
    bool process_dns_slave_write_locked();
    bool flush_dns_slave_writes_locked();
    void apply_reverse_dns_result(const std::string& numericAddress, const std::string& hostname);

    struct EmailChannel {
        ganl::ConnectionHandle handle{ganl::InvalidConnectionHandle};
        // Native socket handle (SOCKET on Windows, int on POSIX).  Do not
        // narrow through int on Win64 — SOCKET is pointer-width (#1801).
        SOCKET fd{INVALID_SOCKET};

        enum class State {
            Connecting,      // Waiting for ConnectSuccess / connect completion
            WaitGreeting,    // Waiting for 220 greeting
            SentEhlo,        // Sent EHLO, waiting for 250
            SentMailFrom,    // Sent MAIL FROM, waiting for 250
            SentRcptTo,      // Sent RCPT TO, waiting for 250
            SentData,        // Sent DATA, waiting for 354
            SentBody,        // Sent headers+body, waiting for 250
            SentQuit,        // Sent QUIT, draining
            Done,
            Error
        };
        State state{State::Connecting};

        // Buffered I/O (same pattern as DnsSlaveChannel)
        std::deque<std::string> pendingWrites;
        std::string currentWrite;
        std::string readBuffer;
        bool writeInterest{false};
        // Completion engines (IOCP) need a postRead buffer; readiness engines
        // ignore it and use SOCKET_READ after a Read event.
        ganl::IoBuffer ioReadBuf{8192};
        bool readPosted{false};

        // #1802: overall SMTP deadline (wall clock); silent peer must not
        // wedge the singleton email_channel_ forever.
        //
        CLinearTimeAbsolute deadline;

        // SMTP conversation data (captured at launch)
        dbref executor{NOTHING};
        std::string recipientAddr;
        std::string subject;
        std::string encodedBody;
        std::string senderAddr;
        std::string senderName;
        std::string ehloHost;
    };
    std::unique_ptr<EmailChannel> email_channel_;

    // Sent one after the other, when the one before is finished.
    //
    static constexpr size_t EMAIL_WAITING_MAX = 100;
    std::deque<std::unique_ptr<EmailChannel>> email_waiting_;

    bool start_email_send(dbref executor, const UTF8* recipient,
                          const UTF8* subject, const UTF8* encodedBody);
    void start_waiting_email();
    void drop_waiting_email();
    void shutdown_email_channel();
    void handle_email_channel_event(const ganl::IoEvent& event);
    bool process_email_read_locked(bool already_filled = false);
    bool process_email_read_event_locked(const ganl::IoEvent& event);
    bool email_arm_read_locked();
    bool flush_email_writes_locked();
    void email_queue_write_locked(const std::string& data);
    void email_advance_state_locked(const std::string& responseLine);
    void email_notify_and_cleanup(const UTF8* message);

    // Attach an externally-created stubslave process (from mux_IPlatform).
    // No-op on platforms without STUB_SLAVE.
    void attach_stubslave(int readFd, int writeFd, int childPid);

#if defined(HAVE_WORKING_FORK) && defined(STUB_SLAVE)
    struct StubSlaveChannel {
        int fd{-1};
        // Bytes already dequeued from Queue_Out but not yet fully written
        // to the socketpair.  Pipe_GetBytes removes data from the queue; a
        // short write or EAGAIN without this remainder would drop module
        // IPC frames (Pass A8 residual).
        std::string writeRemainder;
        // Milliseconds spent in pump_stubslave making no progress at all
        // (#2238).  A synchronous COM call parks the WHOLE server in this
        // pump, so an unbounded wait on a desynced channel is a total,
        // silent, permanent hang -- one such wedge ran 22 days.  Reset on
        // any byte read or written; when it passes the limit the channel is
        // declared dead so the game keeps running without its stubslave.
        int64_t stallMs{0};
    };
    std::unique_ptr<StubSlaveChannel> stubslave_channel_;

    void shutdown_stubslave();
    MUX_RESULT pump_stubslave();
#endif // HAVE_WORKING_FORK && STUB_SLAVE

    void process_tinyMUX_tasks(); // Helper to run timers, quotas etc.

    // Deferred finalization for TLS connections. welcome_user() cannot be
    // called until the TLS handshake completes and the GANL connection
    // reaches Running state, otherwise output sits in applicationOutput_.
    struct PendingFinalization {
        ganl::ConnectionHandle handle;
        bool isTls;
    };
    std::vector<PendingFinalization> pending_finalizations_;

    CLinearTimeAbsolute ltaLastSlice_; // For quota updates
};

// Global adapter instance
extern GanlAdapter g_GanlAdapter;

// Public functions for TinyMUX to call
void ganl_initialize();
void ganl_shutdown();
void ganl_main_loop();
void ganl_send_data_str(DESC* d, const UTF8* data);
void ganl_close_connection(DESC* d, int reason); // TinyMUX reason codes
void ganl_associate_player(DESC* d, dbref player); // Needed after successful login
void do_startslave(dbref executor, dbref caller, dbref enactor,
                   int eval, int key);

#endif // GANL_ADAPTER_H
