#include "kqueue_network_engine.h"
#include "connection.h"
#include "slave_spawn_posix.h"
#include <iostream>
#include <sys/socket.h>
#include <sys/un.h> // sockaddr_un (Unix domain outbound #1840 residual)
#include <netinet/in.h>
#include <netinet/tcp.h> // For TCP_NODELAY
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h> // For strerror, memset
#include <errno.h>
#include <sys/time.h>
#include <vector> // For key iteration during shutdown
#include <netdb.h> // For getaddrinfo

// Debug logging is OFF unless the build defines GANL_DEBUG (#2049).
//
// This gate was previously keyed on NDEBUG, which NOTHING in this project ever
// defines -- not configure.ac, not any Makefile.am, not the generated
// makefiles; CXXFLAGS is `-g -O2`.  So the #else arm was dead code and every
// site here was live in every build, including release tarballs.
//
// Each site is a formatted std::cerr insertion terminated by std::endl, which
// flushes -- a synchronous write(2) per line on the network event path.  It
// cost 40-90% of command throughput.
//
// It is also wrong on Windows for a reason unrelated to speed: io_buffer.cpp,
// iocp_network_engine.cpp and connection.cpp already hardcode their equivalent
// macros to no-ops, noting that stdout/stderr are not valid on a detached
// Windows process.  The same applies here.
//
// Gating on a GANL-specific symbol rather than defining NDEBUG globally: that
// also disables assert() and anything else keyed on it, a far wider blast
// radius than this file needs.
#ifdef GANL_DEBUG
#define GANL_KQUEUE_DEBUG(fd, x) \
    do { std::cerr << "[Kqueue:" << (fd == kqueueFd_ ? "CTL" : std::to_string(fd)) << "] " << x << std::endl; } while (0)
#else
#define GANL_KQUEUE_DEBUG(fd, x) do {} while (0)
#endif

namespace ganl {

KqueueNetworkEngine::KqueueNetworkEngine()
    : keventResults_(128) { // Pre-allocate event result array
    GANL_KQUEUE_DEBUG(0, "Engine Created.");
}

KqueueNetworkEngine::~KqueueNetworkEngine() {
    GANL_KQUEUE_DEBUG(0, "Engine Destroyed.");
    shutdown();
}

bool KqueueNetworkEngine::initialize() {
    GANL_KQUEUE_DEBUG(0, "Initializing...");
    if (kqueueFd_ != -1) {
        GANL_KQUEUE_DEBUG(0, "Already initialized.");
        return true;
    }
    kqueueFd_ = kqueue();
    if (kqueueFd_ == -1) {
        std::cerr << "[Kqueue:CTL] FATAL: Failed to create kqueue instance: " << strerror(errno) << std::endl;
        return false;
    }
    // #1823: control fd must not survive panic exec (mirrors EPOLL_CLOEXEC).
    //
    {
        int fdFlags = fcntl(kqueueFd_, F_GETFD);
        if (fdFlags != -1) {
            (void)fcntl(kqueueFd_, F_SETFD, fdFlags | FD_CLOEXEC);
        }
    }
    GANL_KQUEUE_DEBUG(kqueueFd_, "kqueue() successful.");
    return true;
}

void KqueueNetworkEngine::shutdown() {
    GANL_KQUEUE_DEBUG(0, "Shutdown requested.");
    if (kqueueFd_ == -1) {
        GANL_KQUEUE_DEBUG(0, "Already shut down or not initialized.");
        return;
    }

    // Two-phase shutdown to avoid holding mutex during blocking system calls

    // Phase 1: Capture all the handles we need to close under the lock
    std::vector<int> fdToClose;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Collect all socket fds (both listeners and connections)
        for (const auto& pair : sockets_) {
            fdToClose.push_back(pair.first);
        }

        // Count for logging
        size_t listenerCount = 0;
        for (const auto& pair : sockets_) {
            if (pair.second.type == SocketType::Listener) {
                listenerCount++;
            }
        }

        GANL_KQUEUE_DEBUG(0, "Closing " << listenerCount << " listeners and "
                           << (fdToClose.size() - listenerCount) << " connections...");
    }

    // Phase 2: Close the sockets and unregister from kqueue
    // Doing this outside the lock to prevent blocking while holding mutex
    for (int fd : fdToClose) {
        if (kqueueFd_ != -1) {
            // Unregister both read and write filters for all sockets
            struct kevent ev[2];
            EV_SET(&ev[0], fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
            EV_SET(&ev[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
            kevent(kqueueFd_, ev, 2, nullptr, 0, nullptr); // Ignore errors
        }
        close(fd); // Ignore errors
    }

    // Phase 3: Clean up the map with lock
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_.clear();
    }

    // Close the kqueue fd
    GANL_KQUEUE_DEBUG(kqueueFd_, "Closing kqueue FD.");
    close(kqueueFd_);
    kqueueFd_ = -1;
    GANL_KQUEUE_DEBUG(0, "Shutdown complete.");
}


// --- Listener Management ---

ListenerHandle KqueueNetworkEngine::createListener(const std::string& host, uint16_t port, ErrorCode& error) {
    GANL_KQUEUE_DEBUG(0, "Creating listener for " << host << ":" << port);
    error = 0;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;

    const char* hostCStr = host.empty() ? nullptr : host.c_str();
    std::string portStr = std::to_string(port);

    addrinfo* results = nullptr;
    int gaiResult = ::getaddrinfo(hostCStr, portStr.c_str(), &hints, &results);
    if (gaiResult != 0) {
        if (gaiResult == EAI_SYSTEM) {
            error = errno;
            GANL_KQUEUE_DEBUG(0, "getaddrinfo() system error: " << strerror(error));
        } else {
            error = EINVAL;
            GANL_KQUEUE_DEBUG(0, "getaddrinfo() failed: " << ::gai_strerror(gaiResult));
        }
        return InvalidListenerHandle;
    }

    int fd = -1;
    int lastErr = 0;

    for (addrinfo* ai = results; ai != nullptr; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == -1) {
            lastErr = errno;
            continue;
        }

        int opt = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1) {
            lastErr = errno;
            GANL_KQUEUE_DEBUG(fd, "setsockopt(SO_REUSEADDR) failed: " << strerror(lastErr));
            close(fd);
            fd = -1;
            continue;
        }

        if (!setNonBlocking(fd, error)) {
            GANL_KQUEUE_DEBUG(fd, "setNonBlocking failed: " << strerror(error));
            close(fd);
            fd = -1;
            continue;
        }

        if (ai->ai_family == AF_INET6) {
            int disable = 0;
            // Match epoll/select (#739 residual / Pass B1): dual-stack failure
            // must not be silent — listener still binds IPv6-only.
            if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &disable, sizeof(disable)) == -1) {
                int v6Err = errno;
                std::cerr << "[Kqueue:" << fd << "] WARNING: setsockopt(IPV6_V6ONLY=0) failed; "
                          << "listener will accept IPv6 only: " << strerror(v6Err) << std::endl;
            }
        }

        if (bind(fd, ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen)) == -1) {
            lastErr = errno;
            GANL_KQUEUE_DEBUG(fd, "bind() failed: " << strerror(lastErr));
            close(fd);
            fd = -1;
            continue;
        }

        GANL_KQUEUE_DEBUG(fd, "bind() successful using family " << ai->ai_family << ".");
        lastErr = 0;
        break;
    }

    ::freeaddrinfo(results);

    if (fd == -1) {
        error = lastErr != 0 ? lastErr : EADDRNOTAVAIL;
        return InvalidListenerHandle;
    }

    // Store basic info (listener context is stored in startListening)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_[fd] = SocketInfo{
            SocketType::Listener,
            context: nullptr,     // Context will be set in startListening
            activeReadBuffer: nullptr,
            remoteAddress: ""
        };
    }
    GANL_KQUEUE_DEBUG(fd, "Listener created successfully.");

    return static_cast<ListenerHandle>(fd);
}

ListenerHandle KqueueNetworkEngine::adoptListener(int fd, ErrorCode& error) {
    error = 0;
    if (fd < 0) {
        error = EBADF;
        return InvalidListenerHandle;
    }

    if (kqueueFd_ == -1) {
        error = EINVAL;
        return InvalidListenerHandle;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sockets_.find(fd) != sockets_.end()) {
            error = EEXIST;
            return InvalidListenerHandle;
        }
    }

    if (!setNonBlocking(fd, error)) {
        return InvalidListenerHandle;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_[fd] = SocketInfo{
            SocketType::Listener,
            context: nullptr,
            activeReadBuffer: nullptr,
            remoteAddress: "",
            writeUserContext: nullptr
        };
    }

    GANL_KQUEUE_DEBUG(fd, "Adopted external listener successfully.");
    return static_cast<ListenerHandle>(fd);
}

ConnectionHandle KqueueNetworkEngine::adoptConnection(int fd, void* connectionContext, ErrorCode& error) {
    error = 0;
    if (fd < 0) {
        error = EBADF;
        return InvalidConnectionHandle;
    }

    if (kqueueFd_ == -1) {
        error = EINVAL;
        return InvalidConnectionHandle;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sockets_.find(fd) != sockets_.end()) {
            error = EEXIST;
            return InvalidConnectionHandle;
        }
    }

    if (!setNonBlocking(fd, error)) {
        GANL_KQUEUE_DEBUG(fd, "Failed to set non-blocking on adopted socket: " << strerror(error));
        return InvalidConnectionHandle;
    }

    if (!updateKevent(fd, EVFILT_READ, EV_ADD | EV_ENABLE, error)) {
        GANL_KQUEUE_DEBUG(fd, "Failed to add adopted connection to kqueue: " << strerror(error));
        return InvalidConnectionHandle;
    }

    sockaddr_storage addrStorage;
    socklen_t addrLen = sizeof(addrStorage);
    std::string remoteAddrStr;
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&addrStorage), &addrLen) == 0) {
        NetworkAddress addr(reinterpret_cast<sockaddr*>(&addrStorage), addrLen);
        remoteAddrStr = addr.toString();
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_[fd] = SocketInfo{
            SocketType::Connection,
            context: connectionContext,
            activeReadBuffer: nullptr,
            remoteAddress: remoteAddrStr,
            writeUserContext: nullptr
        };
    }

    GANL_KQUEUE_DEBUG(fd, "Adopted external connection successfully.");
    return static_cast<ConnectionHandle>(fd);
}

ConnectionHandle KqueueNetworkEngine::initiateConnect(const std::string& host, uint16_t port,
                                                      void* connectionContext, ErrorCode& error) {
    error = 0;
    GANL_KQUEUE_DEBUG(0, "Initiating outbound connect to " << host << ":" << port);

    if (kqueueFd_ == -1) {
        error = EINVAL;
        return InvalidConnectionHandle;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    std::string portStr = std::to_string(port);
    addrinfo* results = nullptr;
    int gaiResult = ::getaddrinfo(host.c_str(), portStr.c_str(), &hints, &results);
    if (gaiResult != 0) {
        error = (gaiResult == EAI_SYSTEM) ? errno : EINVAL;
        GANL_KQUEUE_DEBUG(0, "initiateConnect: getaddrinfo failed: "
            << ::gai_strerror(gaiResult));
        return InvalidConnectionHandle;
    }

    int fd = -1;
    int lastErr = 0;
    [[maybe_unused]] bool connectInProgress = false;

    for (addrinfo* ai = results; ai != nullptr; ai = ai->ai_next) {
        int sockFlags = ai->ai_socktype;
#ifdef SOCK_NONBLOCK
        sockFlags |= SOCK_NONBLOCK;
#endif
#ifdef SOCK_CLOEXEC
        sockFlags |= SOCK_CLOEXEC;
#endif

        fd = ::socket(ai->ai_family, sockFlags, ai->ai_protocol);
        if (fd == -1) {
            lastErr = errno;
            continue;
        }

#ifndef SOCK_NONBLOCK
        if (!setNonBlocking(fd, lastErr)) {
            ::close(fd);
            fd = -1;
            continue;
        }
#endif

        int rc = ::connect(fd, ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen));
        if (rc == 0) {
            // Immediate connect: still arm EVFILT_WRITE so processEvents
            // emits ConnectSuccess (#942).
            //
            connectInProgress = false;
            break;
        } else if (errno == EINPROGRESS || errno == EWOULDBLOCK) {
            connectInProgress = true;
            break;
        } else {
            lastErr = errno;
            GANL_KQUEUE_DEBUG(fd, "connect() failed: " << strerror(lastErr));
            ::close(fd);
            fd = -1;
            continue;
        }
    }

    ::freeaddrinfo(results);

    if (fd == -1) {
        error = lastErr != 0 ? lastErr : ECONNREFUSED;
        return InvalidConnectionHandle;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sockets_.find(fd) != sockets_.end()) {
            ::close(fd);
            error = EEXIST;
            return InvalidConnectionHandle;
        }
        sockets_[fd] = SocketInfo{
            SocketType::OutboundConnecting,
            context: connectionContext,
            activeReadBuffer: nullptr,
            remoteAddress: std::string(),
            writeUserContext: nullptr
        };
    }

    // EVFILT_WRITE reports connect completion (or immediate success).
    //
    if (!updateKevent(fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, error)) {
        GANL_KQUEUE_DEBUG(fd, "Failed to add outbound connect to kqueue: "
            << strerror(error));
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_.erase(fd);
        ::close(fd);
        return InvalidConnectionHandle;
    }

    GANL_KQUEUE_DEBUG(fd, "Outbound connect initiated ("
        << (connectInProgress ? "in progress" : "immediate — write fires next poll")
        << ").");
    return static_cast<ConnectionHandle>(fd);
}

ConnectionHandle KqueueNetworkEngine::initiateUnixConnect(const std::string& path,
                                                          void* connectionContext, ErrorCode& error) {
    error = 0;
    GANL_KQUEUE_DEBUG(0, "Initiating outbound Unix connect to " << path);

    if (kqueueFd_ == -1) {
        error = EINVAL;
        return InvalidConnectionHandle;
    }

    int sockFlags = SOCK_STREAM;
#ifdef SOCK_NONBLOCK
    sockFlags |= SOCK_NONBLOCK;
#endif
#ifdef SOCK_CLOEXEC
    sockFlags |= SOCK_CLOEXEC;
#endif

    int fd = ::socket(AF_UNIX, sockFlags, 0);
    if (fd == -1) {
        error = errno;
        return InvalidConnectionHandle;
    }

#ifndef SOCK_NONBLOCK
    {
        ErrorCode nbErr = 0;
        if (!setNonBlocking(fd, nbErr)) {
            error = nbErr != 0 ? nbErr : errno;
            ::close(fd);
            return InvalidConnectionHandle;
        }
    }
#endif

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        error = ENAMETOOLONG;
        ::close(fd);
        return InvalidConnectionHandle;
    }
    strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    [[maybe_unused]] bool connectInProgress = false;
    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    if (rc == 0) {
        connectInProgress = false;
    } else if (errno == EINPROGRESS || errno == EWOULDBLOCK) {
        connectInProgress = true;
    } else {
        error = errno;
        GANL_KQUEUE_DEBUG(fd, "Unix connect() failed: " << strerror(error));
        ::close(fd);
        return InvalidConnectionHandle;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sockets_.find(fd) != sockets_.end()) {
            ::close(fd);
            error = EEXIST;
            return InvalidConnectionHandle;
        }
        SocketInfo info{};
        info.type = SocketType::OutboundConnecting;
        info.context = connectionContext;
        info.activeReadBuffer = nullptr;
        info.remoteAddress = "";
        info.writeUserContext = nullptr;
        sockets_[fd] = info;
    }

    // AF_UNIX almost always completes immediately; EVFILT_WRITE still fires
    // next poll so processEvents emits ConnectSuccess (#942).
    if (!updateKevent(fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, error)) {
        GANL_KQUEUE_DEBUG(fd, "Failed to add Unix outbound connect to kqueue: "
            << strerror(error));
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_.erase(fd);
        ::close(fd);
        return InvalidConnectionHandle;
    }

    GANL_KQUEUE_DEBUG(fd, "Unix outbound connect initiated ("
        << (connectInProgress ? "in progress" : "immediate — write fires next poll")
        << ").");
    return static_cast<ConnectionHandle>(fd);
}

ConnectionHandle KqueueNetworkEngine::spawnSlave(const SlaveSpawnOptions& options, ErrorCode& error) {
#ifndef _WIN32
    return spawnSlavePosix(*this, options, error);
#else
    (void)options;
    error = ENOTSUP;
    return InvalidConnectionHandle;
#endif
}

bool KqueueNetworkEngine::startListening(ListenerHandle listener, void* listenerContext, ErrorCode& error) {
    int fd = static_cast<int>(listener);
    error = 0;
    GANL_KQUEUE_DEBUG(fd, "Starting listening. Context=" << listenerContext);

    // Check if it's a known socket and is a listener
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto sockIt = sockets_.find(fd);
        if (sockIt == sockets_.end() || sockIt->second.type != SocketType::Listener) {
            GANL_KQUEUE_DEBUG(fd, "Error: Invalid or non-listener handle.");
            error = EINVAL;
            return false;
        }
        // Store context in main socket map as well
         sockIt->second.context = listenerContext;
    }


    if (listen(fd, SOMAXCONN) == -1) {
        error = errno;
        GANL_KQUEUE_DEBUG(fd, "listen() failed: " << strerror(error));
        return false;
    }
    GANL_KQUEUE_DEBUG(fd, "listen() successful.");

    // Add listener FD to kqueue for reading (accept events)
    if (!updateKevent(fd, EVFILT_READ, EV_ADD | EV_ENABLE, error)) {
        GANL_KQUEUE_DEBUG(fd, "Failed to add listener to kqueue: " << strerror(error));
        return false;
    }

    // Context is already stored in sockets_ map

    GANL_KQUEUE_DEBUG(fd, "Listener started successfully.");
    return true;
}

void KqueueNetworkEngine::closeListener(ListenerHandle listener) {
    int fd = static_cast<int>(listener);
    GANL_KQUEUE_DEBUG(fd, "Closing listener...");

    // Remove from kqueue (ignore errors, might already be removed)
    if (kqueueFd_ != -1) {
        ErrorCode ignoredError = 0;
        updateKevent(fd, EVFILT_READ, EV_DELETE, ignoredError); // Attempt removal
    }

    // Close socket FD
    if (close(fd) == -1) {
        GANL_KQUEUE_DEBUG(fd, "Warning: close(fd) failed: " << strerror(errno));
    } else {
        GANL_KQUEUE_DEBUG(fd, "close(fd) successful.");
    }

    // Remove from map
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_.erase(fd);
    }
    GANL_KQUEUE_DEBUG(fd, "Listener closed and removed from map.");
}

void KqueueNetworkEngine::detachConnection(ConnectionHandle conn) {
    int fd = static_cast<int>(conn);
    GANL_KQUEUE_DEBUG(fd, "Detaching connection (no close)...");

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sockets_.find(fd);
        if (it == sockets_.end()) {
            GANL_KQUEUE_DEBUG(fd, "Socket not found in map, nothing to detach.");
            return;
        }
        sockets_.erase(it);
    }

    if (kqueueFd_ != -1) {
        ErrorCode ignoredError = 0;
        updateKevent(fd, EVFILT_READ, EV_DELETE, ignoredError);
        updateKevent(fd, EVFILT_WRITE, EV_DELETE, ignoredError);
    }

    GANL_KQUEUE_DEBUG(fd, "Connection detached (fd left open).");
}

void KqueueNetworkEngine::detachListener(ListenerHandle listener) {
    int fd = static_cast<int>(listener);
    GANL_KQUEUE_DEBUG(fd, "Detaching listener (no close)...");

    {
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_.erase(fd);
    }

    if (kqueueFd_ != -1) {
        ErrorCode ignoredError = 0;
        updateKevent(fd, EVFILT_READ, EV_DELETE, ignoredError);
    }

    GANL_KQUEUE_DEBUG(fd, "Listener detached (fd left open).");
}

// --- Connection Management ---

bool KqueueNetworkEngine::associateContext(ConnectionHandle conn, void* context, ErrorCode& error) {
    int fd = static_cast<int>(conn);
    error = 0;
    GANL_KQUEUE_DEBUG(fd, "Associating context=" << context);

    std::lock_guard<std::mutex> lock(mutex_);
    auto sockIt = sockets_.find(fd);
    if (sockIt == sockets_.end()) {
        GANL_KQUEUE_DEBUG(fd, "Error: Cannot associate context, socket not found.");
        error = EBADF;
        return false;
    }
    if (sockIt->second.type != SocketType::Connection) {
        GANL_KQUEUE_DEBUG(fd, "Error: Cannot associate context, socket is not a connection.");
        error = EINVAL;
        return false;
    }

    sockIt->second.context = context;
    GANL_KQUEUE_DEBUG(fd, "Context associated successfully.");
    return true;
}

void KqueueNetworkEngine::closeConnection(ConnectionHandle conn) {
    int fd = static_cast<int>(conn);
    GANL_KQUEUE_DEBUG(fd, "Closing connection...");

    // First check if socket is already closed/removed
    bool socketExists = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        socketExists = sockets_.find(fd) != sockets_.end();

        if (socketExists) {
            // Remove from map under lock
            sockets_.erase(fd);
            GANL_KQUEUE_DEBUG(fd, "Socket removed from map.");
        } else {
            GANL_KQUEUE_DEBUG(fd, "Socket not found in map, likely already closed.");
            return; // Skip further operations if already removed
        }
    }

    // Remove filters from kqueue (ignore errors)
    if (kqueueFd_ != -1) {
        ErrorCode ignoredError = 0;
        updateKevent(fd, EVFILT_READ, EV_DELETE, ignoredError);
        updateKevent(fd, EVFILT_WRITE, EV_DELETE, ignoredError);
    }

    // Attempt graceful shutdown first
    if (::shutdown(fd, SHUT_RDWR) == -1) {
        if (errno != ENOTCONN && errno != EBADF) {
            GANL_KQUEUE_DEBUG(fd, "Warning: shutdown(fd, SHUT_RDWR) failed: " << strerror(errno));
        } else {
            GANL_KQUEUE_DEBUG(fd, "Socket already disconnected or invalid.");
        }
    }

    // Then close the file descriptor
    if (close(fd) == -1) {
        if (errno == EBADF) {
            GANL_KQUEUE_DEBUG(fd, "File descriptor already closed or invalid.");
        } else {
            GANL_KQUEUE_DEBUG(fd, "Warning: close(fd) failed: " << strerror(errno));
        }
    } else {
        GANL_KQUEUE_DEBUG(fd, "close(fd) successful.");
    }

    GANL_KQUEUE_DEBUG(fd, "Connection closed and removed from maps.");
}


// --- I/O Operations ---

bool KqueueNetworkEngine::postRead(ConnectionHandle conn, IoBuffer& buffer, ErrorCode& error) {
    int fd = static_cast<int>(conn);
    error = 0;
    GANL_KQUEUE_DEBUG(fd, "postRead called with IoBuffer@" << &buffer << " (Ensuring EVFILT_READ enabled)");

    // Verify socket exists and is a connection
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto sockIt = sockets_.find(fd);
        if (sockIt == sockets_.end() || sockIt->second.type != SocketType::Connection) {
            GANL_KQUEUE_DEBUG(fd, "Error: postRead on invalid/non-connection handle.");
            error = EBADF;
            return false;
        }

        // Store the IoBuffer reference
        sockIt->second.activeReadBuffer = &buffer;
    }

    // Ensure EVFILT_READ is enabled. Using EV_ADD will add it if not present,
    // or modify it if already present (effectively enabling if disabled).
    if (!updateKevent(fd, EVFILT_READ, EV_ADD | EV_ENABLE, error)) {
        GANL_KQUEUE_DEBUG(fd, "Failed to enable EVFILT_READ: " << strerror(error));

        // Reset buffer reference on failure
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto sockIt = sockets_.find(fd);
            if (sockIt != sockets_.end()) {
                sockIt->second.activeReadBuffer = nullptr;
            }
        }

        // If error is EEXIST or similar, it might already be enabled, which is okay.
        // However, updateKevent should handle this. If it returns false, assume failure.
        return false;
    }

    GANL_KQUEUE_DEBUG(fd, "EVFILT_READ ensured with IoBuffer@" << &buffer);
    return true;
}

bool KqueueNetworkEngine::postWrite(ConnectionHandle conn, const char* data, size_t length, void* userContext, ErrorCode& error) {
    int fd = static_cast<int>(conn);
    error = 0;
    GANL_KQUEUE_DEBUG(fd, "postWrite called" << (userContext ? " with user context" : "") << " (Enabling EVFILT_WRITE)");

    // Verify socket exists and is a connection and store user context
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto sockIt = sockets_.find(fd);
        if (sockIt == sockets_.end() || sockIt->second.type != SocketType::Connection) {
            GANL_KQUEUE_DEBUG(fd, "Error: postWrite on invalid/non-connection handle.");
            error = EBADF;
            return false;
        }

        // Store the user context for the write operation
        sockIt->second.writeUserContext = userContext;
        if (userContext) {
            GANL_KQUEUE_DEBUG(fd, "Stored write user context " << userContext);
        }
    }

    // Enable EVFILT_WRITE. EV_ADD | EV_ENABLE ensures it's added and active.
    // Kqueue's write filter is level-triggered by default, meaning it stays active
    // as long as the socket buffer has space. We disable it in processEvents
    // after generating the Write event.
    if (!updateKevent(fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, error)) {
        GANL_KQUEUE_DEBUG(fd, "Failed to enable EVFILT_WRITE: " << strerror(error));

        // Clear the user context on failure
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto sockIt = sockets_.find(fd);
            if (sockIt != sockets_.end()) {
                sockIt->second.writeUserContext = nullptr;
            }
        }

        return false;
    }

    GANL_KQUEUE_DEBUG(fd, "EVFILT_WRITE enabled.");
    return true;
}

// Backward compatibility implementation
bool KqueueNetworkEngine::postWrite(ConnectionHandle conn, const char* data, size_t length, ErrorCode& error) {
    return postWrite(conn, data, length, nullptr, error);
}

// --- Event Processing ---

int KqueueNetworkEngine::processEvents(int timeoutMs, IoEvent* events, int maxEvents) {
    // Prepare timeout struct
    struct timespec timeoutSpec;
    struct timespec* timeoutPtr = NULL;

    if (timeoutMs >= 0) {
        timeoutSpec.tv_sec = timeoutMs / 1000;
        timeoutSpec.tv_nsec = (timeoutMs % 1000) * 1000000;
        timeoutPtr = &timeoutSpec;
    }

    // GANL_KQUEUE_DEBUG(kqueueFd_, "Waiting for events with timeout=" << timeoutMs << "ms");
    int nfds = kevent(kqueueFd_, NULL, 0, keventResults_.data(), keventResults_.size(), timeoutPtr);
    // GANL_KQUEUE_DEBUG(kqueueFd_, "kevent returned " << nfds);

    if (nfds == -1) {
        if (errno == EINTR) {
            GANL_KQUEUE_DEBUG(kqueueFd_, "kevent interrupted by signal (EINTR).");
            return 0; // Interrupted, no events processed
        }
        std::cerr << "[Kqueue:CTL] CRITICAL: kevent failed: " << strerror(errno) << std::endl;
        return -1; // Indicate critical error
    }

    if (nfds == 0) {
        // Idle timeout, no events. GANL passes telnet negotiation through to
        // netmux's legacy layer, so connections never linger in
        // TelnetNegotiating and there is nothing to sweep here (see #945).
        return 0;
    }

    int eventCount = 0; // Number of IoEvent entries filled

    for (int i = 0; i < nfds && eventCount < maxEvents; ++i) {
        const struct kevent& kev = keventResults_[i];
        int fd = static_cast<int>(kev.ident);
        void* currentContext = nullptr; // Store context retrieved from map

        // Retrieve socket info and context under lock
        bool isListener = false;
        bool isConnection = false;
        bool isOutboundConnecting = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto sockIt = sockets_.find(fd);
            if (sockIt == sockets_.end()) {
                GANL_KQUEUE_DEBUG(fd, "Warning: Event received for unknown/closed socket. Ignoring.");
                // Might have been closed concurrently. Kqueue should remove automatically on close?
                continue;
            }
            currentContext = sockIt->second.context;
            if (sockIt->second.type == SocketType::Listener) {
                isListener = true;
            } else if (sockIt->second.type == SocketType::OutboundConnecting) {
                isOutboundConnecting = true;
            } else {
                isConnection = true;
            }
        } // Release lock

        GANL_KQUEUE_DEBUG(fd, "Processing kevent: filter=" << kev.filter << ", flags=0x" << std::hex << kev.flags << std::dec << ", data=" << kev.data);


        // --- Outbound connect completion (#1840 / #1801) ---
        if (isOutboundConnecting
            && (kev.filter == EVFILT_WRITE || (kev.flags & EV_EOF)
                || (kev.flags & EV_ERROR))) {
            ConnectionHandle connHandle = static_cast<ConnectionHandle>(fd);
            int sockerr = 0;
            if (kev.flags & EV_ERROR) {
                sockerr = static_cast<int>(kev.data);
            } else {
                socklen_t errlen = sizeof(sockerr);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR,
                                 reinterpret_cast<char*>(&sockerr), &errlen) == -1) {
                    sockerr = errno;
                }
            }
            if (sockerr == 0 && (kev.flags & EV_EOF)) {
                sockerr = ECONNREFUSED;
            }

            if (sockerr == 0) {
                GANL_KQUEUE_DEBUG(fd, "Outbound connect succeeded.");
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto sockIt = sockets_.find(fd);
                    if (sockIt != sockets_.end()) {
                        sockIt->second.type = SocketType::Connection;
                    }
                }
                // Drop write interest; arm read for normal connection mode.
                //
                ErrorCode keErr = 0;
                updateKevent(fd, EVFILT_WRITE, EV_DELETE, keErr);
                if (!updateKevent(fd, EVFILT_READ, EV_ADD | EV_ENABLE, keErr)) {
                    GANL_KQUEUE_DEBUG(fd, "Failed to arm EVFILT_READ after connect: "
                        << strerror(keErr));
                }

                if (eventCount < maxEvents) {
                    IoEvent& ev = events[eventCount++];
                    ev = IoEvent{};
                    ev.type = IoEventType::ConnectSuccess;
                    ev.connection = connHandle;
                    ev.context = currentContext;
                    ev.bytesTransferred = 0;
                    ev.error = 0;
                    ev.buffer = nullptr;
                }
            } else {
                GANL_KQUEUE_DEBUG(fd, "Outbound connect failed: " << strerror(sockerr));
                if (eventCount < maxEvents) {
                    IoEvent& ev = events[eventCount++];
                    ev = IoEvent{};
                    ev.type = IoEventType::ConnectFail;
                    ev.connection = connHandle;
                    ev.context = currentContext;
                    ev.bytesTransferred = 0;
                    ev.error = sockerr;
                    ev.buffer = nullptr;
                }
                if (kqueueFd_ != -1) {
                    ErrorCode ignored = 0;
                    updateKevent(fd, EVFILT_WRITE, EV_DELETE, ignored);
                }
                ::close(fd);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    sockets_.erase(fd);
                }
            }
            continue;
        }

        // --- Handle Listener Events ---
        if (isListener && kev.filter == EVFILT_READ) {
            GANL_KQUEUE_DEBUG(fd, "Listener EVFILT_READ - Accepting connections...");
            // Accept multiple connections if available (level-triggered)
             while (eventCount < maxEvents) {
                 ErrorCode acceptError = 0;
                 ConnectionHandle newConn = acceptConnection(fd, acceptError);

                 if (newConn != InvalidConnectionHandle) {
                      GANL_KQUEUE_DEBUG(fd, "Accepted new connection handle: " << newConn);
                      IoEvent& ev = events[eventCount++];
                      ev = IoEvent{}; // zero every field — slots are reused across polls (contract §2)
                      ev.type = IoEventType::Accept;
                      ev.listener = fd;
                      ev.connection = newConn;
                      ev.context = currentContext; // Listener context stored in SocketInfo
                      ev.bytesTransferred = 0;
                      ev.error = 0;
                      ev.remoteAddress = getRemoteNetworkAddress(newConn); // Set the remote address
                      ev.buffer = nullptr; // Accept events carry no I/O buffer; set it so
                                           // the reused events[] slot can't leak a stale
                                           // pointer (#947, docs/ganl-engine-contract.md).
                 } else {
                      // Error accepting
                      if (acceptError == EAGAIN || acceptError == EWOULDBLOCK) {
                           GANL_KQUEUE_DEBUG(fd, "accept() returned EAGAIN/EWOULDBLOCK. No more connections pending.");
                      } else {
                           // Real accept error - report?
                            std::cerr << "[Kqueue:" << fd << "] Error accepting connection: " << strerror(acceptError) << std::endl;
                            // Generate an error event for the listener?
                            if (eventCount < maxEvents) {
                                IoEvent& ev = events[eventCount++];
                                ev = IoEvent{}; // zero every field — slots are reused across polls (contract §2)
                                ev.type = IoEventType::Error;
                                ev.listener = fd;
                                ev.connection = InvalidConnectionHandle;
                                ev.error = acceptError;
                                ev.context = currentContext;
                                // events[] is reused across polls; fully populate the
                                // remaining fields so this listener Error event cannot
                                // inherit stale values (a buffer pointer, byte count, or
                                // remote address) from a prior event in this slot
                                // (#947, docs/ganl-engine-contract.md).
                                ev.bytesTransferred = 0;
                                ev.buffer = nullptr;
                                ev.remoteAddress = NetworkAddress();
                            }
                      }
                      break; // Stop trying to accept on this listener for now
                 }
            } // end while accept loop
        } // end if listener


        // --- Handle Connection Events ---
        else if (isConnection) {
            ConnectionHandle connHandle = static_cast<ConnectionHandle>(fd);
            bool connectionClosed = false; // Flag to prevent processing read/write after close/error
            bool closeEmitted = false;     // Whether the EV_EOF branch actually emitted its Close

            // The client has closed its side without an error, and there may be
            // text to read before the end.  Report it as readable; read()
            // finds the end.
            const bool gracefulEnd = (kev.filter == EVFILT_READ && 0 == kev.fflags);

            // Check for EV_EOF first (often indicates graceful close or error)
            if ((kev.flags & EV_EOF) && !gracefulEnd) {
                 GANL_KQUEUE_DEBUG(fd, "EV_EOF detected.");
                 if (eventCount < maxEvents) {
                     IoEvent& ev = events[eventCount++];
                     closeEmitted = true;
                     ev = IoEvent{}; // zero every field — slots are reused across polls (contract §2)
                     ev.type = IoEventType::Close; // Treat EOF as Close
                     ev.connection = connHandle;
                     ev.context = currentContext;
                     ev.bytesTransferred = 0;
                     // kev.data often contains the socket error code on EOF
                     ev.error = static_cast<ErrorCode>(kev.data);

                     // Include IoBuffer in Close event if available
                     IoBuffer* bufferRef = nullptr;
                     {
                         std::lock_guard<std::mutex> lock(mutex_);
                         auto sockIt = sockets_.find(fd);
                         if (sockIt != sockets_.end()) {
                             bufferRef = sockIt->second.activeReadBuffer;
                             // Clear the buffer reference after generating the event
                             sockIt->second.activeReadBuffer = nullptr;
                         }
                     }

                     if (bufferRef) {
                         ev.buffer = bufferRef;
                         GANL_KQUEUE_DEBUG(fd, "Generated Close event with IoBuffer@" << bufferRef);
                     } else {
                         GANL_KQUEUE_DEBUG(fd, "Generated Close event without IoBuffer");
                     }
                 }
                 connectionClosed = true;
            }

            // Check for EV_ERROR (independent of EOF)
            if (kev.flags & EV_ERROR) {
                GANL_KQUEUE_DEBUG(fd, "EV_ERROR detected.");
                // Prioritize Error over a Close from EV_EOF: overwrite the Close
                // we just emitted for THIS fd.  Key on closeEmitted, not
                // connectionClosed — if the budget suppressed the Close,
                // eventCount-1 is some OTHER connection's slot and overwriting
                // it would corrupt that event.
                int currentEventIndex = closeEmitted ? eventCount - 1 : eventCount;

                // Only get the buffer reference if we haven't already processed it in EV_EOF
                IoBuffer* bufferRef = nullptr;
                if (!closeEmitted) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto sockIt = sockets_.find(fd);
                    if (sockIt != sockets_.end()) {
                        bufferRef = sockIt->second.activeReadBuffer;
                        // Clear the buffer reference after generating the event
                        sockIt->second.activeReadBuffer = nullptr;
                    }
                }

                if (currentEventIndex < maxEvents) {
                    if (!closeEmitted) eventCount++; // Only increment if not overwriting Close
                    IoEvent& ev = events[currentEventIndex];
                    // When overwriting the Close, carry its buffer reference
                    // into the Error event before zeroing the slot.
                    if (closeEmitted && bufferRef == nullptr) {
                        bufferRef = ev.buffer;
                    }
                    ev = IoEvent{}; // zero every field — slots are reused across polls (contract §2)
                    ev.type = IoEventType::Error;
                    ev.connection = connHandle;
                    ev.context = currentContext;
                    ev.bytesTransferred = 0;
                    // kev.data contains the error code when EV_ERROR is set
                    ev.error = static_cast<ErrorCode>(kev.data);

                    // Include buffer in Error event if available
                    if (bufferRef) {
                        ev.buffer = bufferRef;
                        GANL_KQUEUE_DEBUG(fd, "Generated Error event with IoBuffer@" << bufferRef);
                    } else {
                        GANL_KQUEUE_DEBUG(fd, "Generated Error event. Error code: " << ev.error << " (" << getErrorString(ev.error) << ")");
                    }
                }
                connectionClosed = true;
            }

            // Handle Read Readiness (if not closed/errored)
            if (!connectionClosed && kev.filter == EVFILT_READ) {
                GANL_KQUEUE_DEBUG(fd, "EVFILT_READ detected. Available bytes hint: " << kev.data);
                 if (eventCount < maxEvents) {
                     IoEvent& ev = events[eventCount++];
                     ev = IoEvent{}; // zero every field — slots are reused across polls (contract §2)
                     ev.type = IoEventType::Read;
                     ev.connection = connHandle;
                     ev.context = currentContext;
                     // kev.data provides hint of bytes available, but we signal readiness (0)
                     ev.bytesTransferred = 0; // Signal readiness
                     ev.error = 0;

                     // Include IoBuffer in the event
                     IoBuffer* bufferRef = nullptr;
                     {
                         std::lock_guard<std::mutex> lock(mutex_);
                         auto sockIt = sockets_.find(fd);
                         if (sockIt != sockets_.end()) {
                             bufferRef = sockIt->second.activeReadBuffer;
                             // Clear the buffer reference after generating the event
                             sockIt->second.activeReadBuffer = nullptr;
                         }
                     }

                     if (bufferRef) {
                         ev.buffer = bufferRef;
                         GANL_KQUEUE_DEBUG(fd, "Generated Read event with IoBuffer@" << bufferRef);
                     } else {
                         GANL_KQUEUE_DEBUG(fd, "Generated Read event without IoBuffer");
                     }
                     // NOTE: Connection::handleRead *must* loop read() until EAGAIN because filter is level-triggered
                 } else {
                     GANL_KQUEUE_DEBUG(fd, "Max events reached, skipping EVFILT_READ handling.");
                 }
            }

            // Handle Write Readiness (if not closed/errored)
            if (!connectionClosed && kev.filter == EVFILT_WRITE) {
                GANL_KQUEUE_DEBUG(fd, "EVFILT_WRITE detected. Available buffer space hint: " << kev.data);
                 if (eventCount < maxEvents) {
                    IoEvent& ev = events[eventCount++];
                    ev = IoEvent{}; // zero every field — slots are reused across polls (contract §2)
                    ev.type = IoEventType::Write;
                    ev.connection = connHandle;

                    // Check if a write user context is available
                    void* writeContext = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        auto sockIt = sockets_.find(fd);
                        if (sockIt != sockets_.end()) {
                            writeContext = sockIt->second.writeUserContext;
                        }
                    }

                    // Use the write user context if available, otherwise use the connection context
                    if (writeContext) {
                        ev.context = writeContext;
                        GANL_KQUEUE_DEBUG(fd, "Using write user context " << writeContext << " for Write event");
                    } else {
                        ev.context = currentContext;
                    }

                    // kev.data provides hint of buffer space, but we signal readiness (0)
                    ev.bytesTransferred = 0; // Signal readiness
                    ev.error = 0;
                    ev.buffer = nullptr; // Write operations don't use buffer reference
                    GANL_KQUEUE_DEBUG(fd, "Generated Write event.");
                    // NOTE: Connection::handleWrite *must* loop write() until EAGAIN or buffer empty

                    // IMPORTANT: Disable EVFILT_WRITE after generating the event
                    // to prevent spinning, as it's level-triggered.
                    ErrorCode disableError = 0;
                    GANL_KQUEUE_DEBUG(fd, "Disabling EVFILT_WRITE after generating Write event.");

                    // Clear the write user context since we've completed the operation
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        auto sockIt = sockets_.find(fd);
                        if (sockIt != sockets_.end()) {
                            if (sockIt->second.writeUserContext) {
                                GANL_KQUEUE_DEBUG(fd, "Cleared write user context after generating Write event");
                                sockIt->second.writeUserContext = nullptr;
                            }
                        }
                    }

                    // Use EV_DISABLE instead of EV_DELETE if we might need it again soon.
                    // Using EV_DELETE might be simpler if postWrite always uses EV_ADD. Let's use EV_DISABLE.
                    if (!updateKevent(fd, EVFILT_WRITE, EV_DISABLE, disableError)) {
                          GANL_KQUEUE_DEBUG(fd, "Error disabling EVFILT_WRITE: " << getErrorString(disableError));
                          // Consider generating an error event or closing?
                    } else {
                          GANL_KQUEUE_DEBUG(fd, "EVFILT_WRITE disabled.");
                    }

                 } else {
                      GANL_KQUEUE_DEBUG(fd, "Max events reached, skipping EVFILT_WRITE handling.");
                 }
            }
        } // end if connection
    } // end for loop through kevents

    return eventCount;
}


// --- Utility Methods ---

std::string KqueueNetworkEngine::getRemoteAddress(ConnectionHandle conn) {
    // We can leverage the NetworkAddress class for consistent formatting
    return getRemoteNetworkAddress(conn).toString();
}

NetworkAddress KqueueNetworkEngine::getRemoteNetworkAddress(ConnectionHandle conn) {
    int fd = static_cast<int>(conn);
    sockaddr_storage addrStorage; // Use sockaddr_storage for IPv4/IPv6 compatibility
    socklen_t addrLen = sizeof(addrStorage);

    if (getpeername(fd, reinterpret_cast<sockaddr*>(&addrStorage), &addrLen) == -1) {
        GANL_KQUEUE_DEBUG(fd, "getpeername failed: " << strerror(errno));
        return NetworkAddress(); // Return invalid address
    }

    // Create and return NetworkAddress from the raw sockaddr
    return NetworkAddress(reinterpret_cast<sockaddr*>(&addrStorage), addrLen);
}

std::string KqueueNetworkEngine::getErrorString(ErrorCode error) {
    return strerror(error);
}

// #1823: also set FD_CLOEXEC so panic exec inherits no networking fds.
//
bool KqueueNetworkEngine::setNonBlocking(int fd, ErrorCode& error) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) {
        error = errno;
        GANL_KQUEUE_DEBUG(fd, "fcntl(F_GETFL) failed: " << strerror(error));
        return false;
    }

    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        error = errno;
        GANL_KQUEUE_DEBUG(fd, "fcntl(F_SETFL, O_NONBLOCK) failed: " << strerror(error));
        return false;
    }

    int fdFlags = fcntl(fd, F_GETFD);
    if (fdFlags == -1) {
        error = errno;
        GANL_KQUEUE_DEBUG(fd, "fcntl(F_GETFD) failed: " << strerror(error));
        return false;
    }
    if (fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC) == -1) {
        error = errno;
        GANL_KQUEUE_DEBUG(fd, "fcntl(F_SETFD, FD_CLOEXEC) failed: " << strerror(error));
        return false;
    }
    GANL_KQUEUE_DEBUG(fd, "Set non-blocking + CLOEXEC successfully.");
    return true;
}

ConnectionHandle KqueueNetworkEngine::acceptConnection(ListenerHandle listener, ErrorCode& error) {
    int listenerFd = static_cast<int>(listener);
    sockaddr_storage clientAddr;
    socklen_t clientLen = sizeof(clientAddr);
    error = 0;

    int clientFd = accept(listenerFd, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);

    if (clientFd == -1) {
        error = errno;
        // Don't log EAGAIN/EWOULDBLOCK as errors here, handled in processEvents
        return InvalidConnectionHandle;
    }
    GANL_KQUEUE_DEBUG(listenerFd, "accept() successful. New FD: " << clientFd);

    // Create a NetworkAddress object from the client address immediately after accept
    NetworkAddress remoteAddr(reinterpret_cast<sockaddr*>(&clientAddr), clientLen);
    GANL_KQUEUE_DEBUG(clientFd, "Client address: " << remoteAddr.toString());

    // Set non-blocking for the new socket
    if (!setNonBlocking(clientFd, error)) {
        GANL_KQUEUE_DEBUG(clientFd, "Failed to set non-blocking on accepted socket: " << strerror(error));
        close(clientFd);
        return InvalidConnectionHandle;
    }

    // #2194: Disable Nagle on accepted client sockets, matching IOCP.  Output
    // is already coalesced per flush, so this does not increase packet count
    // for normal traffic; it stops the kernel from holding a flush the server
    // has already decided to send until the peer ACKs the previous one.
    // Non-fatal: a latency hint failing is no reason to drop the connection.
    //
    {
        int opt = 1;
        if (setsockopt(clientFd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt)) == -1) {
            GANL_KQUEUE_DEBUG(clientFd, "setsockopt(TCP_NODELAY) failed: " << strerror(errno));
        }
    }

    // Add the new connection socket to kqueue for reading
    // Use EV_ADD | EV_ENABLE. Default is level-triggered.
    if (!updateKevent(clientFd, EVFILT_READ, EV_ADD | EV_ENABLE, error)) {
        GANL_KQUEUE_DEBUG(clientFd, "Failed to add new connection to kqueue: " << strerror(error));
        close(clientFd);
        return InvalidConnectionHandle;
    }
    GANL_KQUEUE_DEBUG(clientFd, "Added EVFILT_READ for new connection.");

    // Store info about the new socket
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Use the address we already captured
        std::string remoteAddrStr = remoteAddr.toString();

        sockets_[clientFd] = SocketInfo{
            SocketType::Connection,
            context: nullptr,
            activeReadBuffer: nullptr,
            remoteAddress: remoteAddrStr,
            writeUserContext: nullptr
        };
    }
    GANL_KQUEUE_DEBUG(clientFd, "New connection socket registered.");

    return static_cast<ConnectionHandle>(clientFd);
}

// Helper to add/modify/delete kqueue events
bool KqueueNetworkEngine::updateKevent(int fd, short filter, u_short flags, ErrorCode& error) {
     if (kqueueFd_ == -1) {
        error = EBADF; // Kqueue not initialized
        return false;
     }

     struct kevent ev;
     // EV_SET(&ev, ident, filter, flags, fflags, data, udata);
     // udata can be used to pass context pointer, but requires care as kevent() takes an array.
     // Using the map lookup in processEvents is safer/simpler for now.
     EV_SET(&ev, fd, filter, flags, 0, 0, nullptr);

     GANL_KQUEUE_DEBUG(fd, "Updating kevent: filter=" << filter << ", flags=0x" << std::hex << flags << std::dec);

     if (kevent(kqueueFd_, &ev, 1, nullptr, 0, nullptr) == -1) {
        error = errno;
        // Don't log ENOENT error for DELETE operations, it's expected if already removed.
        if (!(flags & EV_DELETE && error == ENOENT)) {
             GANL_KQUEUE_DEBUG(fd, "kevent() update failed: " << strerror(error));
        }
        // Check for EBADF which might mean the fd was closed concurrently
        if (error == EBADF) {
            std::lock_guard<std::mutex> lock(mutex_);
            sockets_.erase(fd); // Clean up map if fd is bad
        }
        return false;
     }

     GANL_KQUEUE_DEBUG(fd, "kevent() update successful.");
     return true;
}


} // namespace ganl
