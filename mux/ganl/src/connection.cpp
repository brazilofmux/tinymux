#include <connection.h>
#include <network_engine.h>
#include <secure_transport.h>
#include <protocol_handler.h>
#include <session_manager.h>

#include <iomanip>
#include <memory>
#include <string>
#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <set>

// Platform-specific includes
#if defined(_WIN32) || defined(WIN32)
    // Windows includes
#include <WinSock2.h>
#include <Windows.h>
#include <WS2tcpip.h>
// Windows error codes
#ifndef EAGAIN
#define EAGAIN WSAEWOULDBLOCK
#endif
#ifndef EWOULDBLOCK
#define EWOULDBLOCK WSAEWOULDBLOCK
#endif
#ifndef EINTR
#define EINTR WSAEINTR
#endif
#ifndef EPIPE
#define EPIPE WSAECONNRESET
#endif
// Function mappings
#define read(fd, buf, len) recv((SOCKET)(fd), (char*)(buf), (int)(len), 0)
#define write(fd, buf, len) send((SOCKET)(fd), (const char*)(buf), (int)(len), 0)
#define MIN min
#else
    // Unix includes
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#define MIN std::min
#endif

// Include appropriate headers based on platform
#ifdef _WIN32
#include <winsock2.h>
#define GANL_READ(fd, buf, len) ::recv(fd, buf, (int)len, 0)
#define GANL_WRITE(fd, buf, len) ::send(fd, buf, (int)len, 0)
#define GANL_SOCKET_ERROR SOCKET_ERROR
#define GANL_WOULDBLOCK WSAEWOULDBLOCK
#define GANL_INTR WSAEINTR // Although EINTR is less common in Winsock I/O
#define GANL_LAST_ERROR() WSAGetLastError()
using SocketReturnType = int; // recv/send return int
#else
#include <unistd.h>
#include <errno.h>
#define GANL_READ(fd, buf, len) ::read(fd, buf, len)
#define GANL_WRITE(fd, buf, len) ::write(fd, buf, len)
#define GANL_SOCKET_ERROR -1
#define GANL_WOULDBLOCK EWOULDBLOCK
#define GANL_AGAIN EAGAIN // Need both for POSIX
#define GANL_INTR EINTR
#define GANL_LAST_ERROR() errno
using SocketReturnType = ssize_t; // read/write return ssize_t
#endif

// Debug logging is OFF unless the build defines GANL_DEBUG (#2049, #2054).
// ganl_debug.h picks a sink that is valid on a detached Windows service, which
// is what the hardcoded no-op here used to be working around.
#include "ganl_debug.h"
#define GANL_CONN_DEBUG(handle, x) GANL_DEBUG_EMIT("Conn", handle, x)

namespace ganl {

// --- Constructor / Destructor ---

ConnectionBase::ConnectionBase(ConnectionHandle handle, NetworkEngine& engine,
                       SecureTransport* secureTransport,
                       ProtocolHandler& protocolHandler,
                       SessionManager& sessionManager)
    : handle_(handle),
      networkEngine_(engine),
      secureTransport_(secureTransport), // Can be nullptr
      protocolHandler_(protocolHandler),
      sessionManager_(sessionManager),
      encryptedInput_(8192),   // Raw network data
      decryptedInput_(8192),   // After TLS decryption
      applicationInput_(4096), // After telnet processing (lines/commands)
      applicationOutput_(4096),// Application data to send (raw text)
      formattedOutput_(8192),  // After telnet/formatting (colors, MXP etc)
      encryptedOutput_(8192)   // After TLS encryption (or direct copy if no TLS)
{
    GANL_CONN_DEBUG(handle_, "Constructed. SecureTransport=" << (secureTransport_ ? "Yes" : "No"));
}

// In connection.cpp
ConnectionBase::~ConnectionBase() {
    GANL_CONN_DEBUG(handle_, "Destructor executing. Final State was: " << static_cast<int>(getState()));

    // If the connection wasn't properly closed via the handleClose pathway
    if (getState() != ConnectionState::Closed) {
        GANL_CONN_DEBUG(handle_, "WARNING: Destructor called on non-closed connection (State: " << static_cast<int>(getState()) << "). Forcing cleanup.");

        // Request socket close if needed
        if (!socketClosed_ && getState() != ConnectionState::Closing) {
            GANL_CONN_DEBUG(handle_, "Requesting network engine to close the connection.");
            networkEngine_.closeConnection(handle_);
            socketClosed_ = true;
        } else {
            GANL_CONN_DEBUG(handle_, "Socket already closed or in closing state. Skipping network engine close.");
        }

        // Perform resource cleanup if not already done
        if (!resourcesCleanedUp_) {
            // Mark destructor-driven teardown BEFORE cleanupResources runs.
            // cleanupResources -> sessionManager_.onConnectionClose can re-enter
            // the adapter's send path; the flag lets that path detect it is
            // operating on an object whose destructor is in progress and skip
            // the work (#802), independent of which disconnect reason we use.
            inTeardown_ = true;
            // Use ServerShutdown as the reason for this unexpected/forced closure if no reason set
            if (disconnectReason_ == DisconnectReason::Unknown) {
                disconnectReason_ = DisconnectReason::ServerShutdown;
            }
            cleanupResources(disconnectReason_);
        } else {
            GANL_CONN_DEBUG(handle_, "Resources already cleaned up. Skipping cleanup in destructor.");
        }

        // DO NOT transition state here. The object is being destroyed.
        GANL_CONN_DEBUG(handle_, "Forced cleanup complete in destructor.");
    }
    else {
        GANL_CONN_DEBUG(handle_, "Connection already closed. Normal destruction sequence.");
    }
    // Buffers clean themselves up via RAII.
}
// --- Initialization ---

// In connection.cpp, update the initialize method to handle null secureTransport

bool ConnectionBase::initialize(bool useTls) {
    GANL_CONN_DEBUG(handle_, "Initializing. useTls=" << useTls << ", SecureTransport Provided: " << (secureTransport_ != nullptr));
    useTls_ = useTls && secureTransport_ != nullptr;
    transitionToState(ConnectionState::Initializing); // Explicitly set initial state

    // Associate this Connection object pointer with the network handle
    ErrorCode error = 0;
    if (!networkEngine_.associateContext(handle_, this, error)) {
        // Close the accepted socket we are about to stop managing.  The other
        // failure branches below (onConnectionOpen, TLS/telnet) already close;
        // this one used to return without closing, leaking the fd (the adapter's
        // initialize()-failed path only erases its maps, it does not close).
        networkEngine_.closeConnection(handle_);
        socketClosed_ = true;
        transitionToState(ConnectionState::Closed); // Mark as unusable
        return false;
    }

    // Create session with the manager *before* potential TLS handshake requires interaction
    sessionId_ = sessionManager_.onConnectionOpen(handle_, getRemoteAddress());
    if (sessionId_ == InvalidSessionId) {
        networkEngine_.closeConnection(handle_); // Ask network to close socket
        transitionToState(ConnectionState::Closing); // Move to closing state
        return false;
    }

    // Start the state machine: TLS Handshake or Telnet Negotiation
    if (useTls_) {
        startTlsHandshake();
    }
    else {
        // Skip TLS, go straight to telnet negotiation
        startTelnetNegotiation();
        if (!postRead()) {
            close(DisconnectReason::NetworkError);
            return false;
        }
    }

    // Check if startTlsHandshake or startTelnetNegotiation failed and closed the connection
    if (state_ == ConnectionState::Closing || state_ == ConnectionState::Closed) {
        return false;
    }

    return true;
}

// --- Event Handling ---

void ConnectionBase::handleNetworkEvent(const IoEvent& event) {
    // Ensure the context matches this connection object
    if (event.context != this) {
         // Avoid processing events not meant for this instance
         return;
    }

    GANL_CONN_DEBUG(handle_, "Received Network Event: Type=" << static_cast<int>(event.type)
              << ", Bytes=" << event.bytesTransferred << ", Error=" << event.error);

    // Once closing or closed, do not feed inbound data back through the
    // protocol/TLS pipeline (#798): a non-deferred close() runs
    // cleanupResources() synchronously, destroying the per-connection
    // protocol and TLS contexts, so a still-queued Read event would call
    // handleRead -> processSecureData / processProtocolData on torn-down
    // state.  Write events are deliberately still processed so a deferred
    // close can drain its remaining output (closeAfterWriteDrain_, #795),
    // and Close/Error events still finalize the teardown.
    if (isClosingOrClosed() && event.type == IoEventType::Read) {
         GANL_CONN_DEBUG(handle_, "Ignoring Read event on closing/closed connection.");
         return;
    }

    // Once fully closed, ignore all remaining stray events except Error.
    if (getState() == ConnectionState::Closed && event.type != IoEventType::Error) {
         GANL_CONN_DEBUG(handle_, "Ignoring event, connection already closed.");
         return;
    }

    switch (event.type) {
        case IoEventType::Read:
            // Verify buffer handling - for IoBuffer integration
            if (event.buffer != &encryptedInput_) {
                // This is only a sanity check - the buffer reference should match our buffer
                GANL_CONN_DEBUG(handle_, "Warning: Read event buffer (" << event.buffer
                          << ") doesn't match encryptedInput_ (" << &encryptedInput_ << ")");
            }

            // Ensure bytesTransferred doesn't exceed buffer space (shouldn't happen
            // with correct postRead; readiness engines always report 0, so only a
            // buggy completion engine could trip this).  A Read event's error field
            // is 0, so routing through handleError(event.error) logged a misleading
            // "Error: 0" — state the real reason and close directly (issue #953).
            if (event.bytesTransferred > encryptedInput_.writableBytes() && pendingRead_) {
                GANL_CONN_DEBUG(handle_, "Read overflow: engine reported " << event.bytesTransferred
                          << " bytes but only " << encryptedInput_.writableBytes() << " writable. Closing.");
                ganl::logMessage("CONN[%u] read overflow: engine reported %zu bytes, buffer has %zu writable",
                                 (unsigned)handle_, (size_t)event.bytesTransferred,
                                 encryptedInput_.writableBytes());
                close(DisconnectReason::NetworkError);
                break;
            }
            handleRead(event.bytesTransferred);
            break;

        case IoEventType::Write:
            handleWrite(event.bytesTransferred);
            break;

        case IoEventType::Close:
            // This event confirms the socket is closed at the OS level
            handleClose();
            break;

        case IoEventType::Error:
            handleError(event.error);
            break;

        default:
            GANL_CONN_DEBUG(handle_, "Warning: Received unexpected event type: " << static_cast<int>(event.type));
            break;
    }

    // After handling an event, check if more writing is needed (e.g., TLS generated data during read processing)
    // Do this check only if the connection wasn't closed by the event handler.
    if (!isClosingOrClosed()) {
        IoBuffer& encryptedOutput = encryptedOutput_;
        if (encryptedOutput.readableBytes() > 0 && !pendingWriteFlag()) {
             GANL_CONN_DEBUG(handle_, "Data found in encryptedOutput_ after event processing. Posting write.");
             postWrite();
         }
    }
}

// --- Data Flow ---

// Single egress path for protocol/application bytes (#950).
//
// TLS + established  → processOutgoing into encryptedOutput_
// non-TLS            → plain append into encryptedOutput_
// TLS + !established → never cleartext.  If retainIfTlsNotReady, leave source
//                      unconsumed so a member buffer can flush later; else drop.
//
bool ConnectionBase::egressToWire(IoBuffer& source, bool retainIfTlsNotReady,
                                  const char* what)
{
    if (source.readableBytes() == 0) {
        return true;
    }

    if (useTls_ && secureTransport_ != nullptr) {
        if (secureTransport_->isEstablished(handle_)) {
            GANL_CONN_DEBUG(handle_, "Encrypting " << source.readableBytes()
                      << " bytes of " << what << " through TLS.");
            TlsResult result = secureTransport_->processOutgoing(
                handle_, source, encryptedOutput_, true);
            GANL_CONN_DEBUG(handle_, "TLS processOutgoing (" << what
                      << ") result: " << static_cast<int>(result)
                      << ". encryptedOutput_ size now: "
                      << encryptedOutput_.readableBytes());
            if (result == TlsResult::Error || result == TlsResult::Closed) {
                GANL_CONN_DEBUG(handle_, "TLS error sending " << what << ": "
                          << secureTransport_->getLastTlsErrorString(handle_)
                          << ". Closing.");
                close(DisconnectReason::TlsError);
                return false;
            }
            return true;
        }

        // Mid/failed (re)negotiation window: NEVER emit cleartext on a TLS
        // socket.  That is a confidentiality downgrade (#950).
        if (retainIfTlsNotReady) {
            GANL_CONN_DEBUG(handle_, "TLS not established; retaining "
                      << source.readableBytes() << " bytes of " << what
                      << " (no cleartext egress).");
        } else {
            GANL_CONN_DEBUG(handle_, "TLS not established; dropping "
                      << source.readableBytes() << " bytes of " << what
                      << " (no cleartext egress).");
            source.clear();
        }
        return true;
    }

    GANL_CONN_DEBUG(handle_, "TLS not used. Copying " << source.readableBytes()
              << " bytes of " << what << " directly to encryptedOutput_.");
    encryptedOutput_.append(source.readPtr(), source.readableBytes());
    source.clear();
    return true;
}

void ConnectionBase::sendDataToClient(const std::string& data) {
    GANL_CONN_DEBUG(handle_, "Received " << data.length() << " bytes from application to send.");

    if (isClosingOrClosed()) {
        GANL_CONN_DEBUG(handle_, "Attempted to send data on closing/closed connection. Ignoring.");
        return;
    }

    if (data.empty()) {
         GANL_CONN_DEBUG(handle_, "Ignoring empty data send request.");
         return;
    }

    // 1. Add data to application output buffer
    applicationOutput_.append(data.c_str(), data.length());
    GANL_CONN_DEBUG(handle_, "Appended data to applicationOutput_. Size now: " << applicationOutput_.readableBytes());

    // Process if we are in a state where sending is allowed (e.g., Running)
    // During negotiation, sending app data might be deferred or disallowed by protocol handler.
    // For now, let's assume formatOutput handles this.
    if (getState() == ConnectionState::Running || getState() == ConnectionState::TelnetNegotiating) { // Allow during negotiation too? Check ProtocolHandler contract.
        // 2. Format the data (Telnet commands, colors, encoding etc.)
        // Note: formatOutput reads from applicationOutput_ and writes to formattedOutput_.
        // Do NOT clear formattedOutput_ here: if a previous processOutgoing()
        // returned WantRead/WantWrite it may have left un-encrypted plaintext in
        // this buffer, and clearing would silently drop it (#949). formatOutput()
        // appends and processOutgoing() consumes only what it encrypts, so any
        // leftover bytes are preserved in order and flushed on the next send.
        // (#948 closes the only current trigger — client-initiated renegotiation
        // — but retaining the bytes is correct regardless. The non-TLS path
        // clears formattedOutput_ inside egressToWire after copying it out.)
        if (!protocolHandler_.formatOutput(handle_, applicationOutput_, formattedOutput_, true)) {
            GANL_CONN_DEBUG(handle_, "Error formatting output data: " << protocolHandler_.getLastProtocolErrorString(handle_) << ". Closing.");
            close(DisconnectReason::ProtocolError);
            return;
        }
        // Explicitly passing consumeInput=true ensures applicationOutput_ is consumed by the method
        GANL_CONN_DEBUG(handle_, "Formatted data. formattedOutput_ size: " << formattedOutput_.readableBytes());

        // 3. Encrypt or plain-copy via the single #950-safe egress helper.
        // Retain formattedOutput_ if TLS is not yet established so a later
        // send can flush once the session is ready.
        if (!egressToWire(formattedOutput_, /*retainIfTlsNotReady=*/true,
                          "application data")) {
            return;
        }

        // 4. Post write operation if not already pending
        if (encryptedOutput_.readableBytes() > 0 && !pendingWrite_) {
            GANL_CONN_DEBUG(handle_, "Posting write for " << encryptedOutput_.readableBytes() << " bytes.");
            postWrite();
        } else if (pendingWrite_) {
             GANL_CONN_DEBUG(handle_, "Write already pending. New data queued in encryptedOutput_ (" << encryptedOutput_.readableBytes() << " total).");
        } else {
             GANL_CONN_DEBUG(handle_, "No data in encryptedOutput_ to write.");
        }
    } else {
         GANL_CONN_DEBUG(handle_, "Cannot send application data in current state: " << static_cast<int>(getState()));
         // Data remains buffered in applicationOutput_
    }
}

void ConnectionBase::processSecureData() {
    // Called when encryptedInput_ has data (or during handshake start)
    IoBuffer& encryptedInput = encryptedInput_;
    IoBuffer& decryptedInput = decryptedInput_;
    IoBuffer& encryptedOutput = encryptedOutput_;

    if (getState() == ConnectionState::TlsHandshaking) {
        GANL_CONN_DEBUG(handle_, "Continuing TLS Handshake...");
        continueTlsHandshake();
        return;
    }

    // Regular data processing after handshake
    GANL_CONN_DEBUG(handle_, "Processing incoming TLS data (" << encryptedInput.readableBytes() << " bytes available)");
    TlsResult result = secureTransport_->processIncoming(
        handle_, encryptedInput, decryptedInput, encryptedOutput, true);

    GANL_CONN_DEBUG(handle_, "TLS processIncoming result: " << static_cast<int>(result)
              << ". encryptedInput_ remaining=" << encryptedInput.readableBytes()
              << ", decryptedInput_ added=" << decryptedInput.readableBytes() // Assumes buffer was empty before call
              << ", encryptedOutput_ added=" << encryptedOutput.readableBytes());

    switch (result) {
        case TlsResult::Success:
            // Data successfully processed (decrypted or handshake message handled).
            // May have generated handshake data to send back in encryptedOutput_.
            break;

        case TlsResult::WantRead:
            // TLS layer needs more data from the network. Stop processing for now.
            GANL_CONN_DEBUG(handle_, "TLS needs more data (WantRead).");
            // Ensure a read is posted (handleRead will do this).
            break;

        case TlsResult::WantWrite:
            // TLS layer needs to send data (handshake messages). Stop processing input for now.
            GANL_CONN_DEBUG(handle_, "TLS needs to write data (WantWrite).");
            // Ensure write is posted (handleNetworkEvent or handleRead will check encryptedOutput_)
            if (encryptedOutput.readableBytes() > 0 && !pendingWriteFlag()) {
                 postWrite();
            }
            break;

        case TlsResult::Closed:
            // TLS session closed gracefully by peer during read.
            GANL_CONN_DEBUG(handle_, "TLS session closed by peer.");
            close(DisconnectReason::UserQuit); // Or TlsError? UserQuit seems better for clean TLS close.
            break;

        case TlsResult::Error:
        default:
            // Unrecoverable TLS error.
            GANL_CONN_DEBUG(handle_, "TLS Error: " << secureTransport_->getLastTlsErrorString(handle_) << ". Closing.");
            close(DisconnectReason::TlsError);
            break;
    }
}

bool ConnectionBase::processProtocolData() {
    // Called when decryptedInput_ has data
    IoBuffer& decryptedInput = decryptedInput_;
    IoBuffer& encryptedOutput = encryptedOutput_;

    IoBuffer telnetResponses(1024); // Buffer for responses generated by processInput

    // Process input: Telnet commands, line assembly, encoding conversion.
    // Reads from decryptedInput_, writes application lines to applicationInput_,
    // writes telnet responses to telnetResponses.
    GANL_CONN_DEBUG(handle_, "Calling protocolHandler_.processInput. decryptedInput_=" << decryptedInput.readableBytes());
    bool success = protocolHandler_.processInput(handle_, decryptedInput, applicationInput_, telnetResponses, true);

    GANL_CONN_DEBUG(handle_, "protocolHandler_.processInput result: " << success
              << ". decryptedInput_ remaining=" << decryptedInput.readableBytes()
              << ", applicationInput_ added=" << applicationInput_.readableBytes() // Assumes buffer was empty
              << ", telnetResponses generated=" << telnetResponses.readableBytes());

    if (!success) {
        GANL_CONN_DEBUG(handle_, "Protocol processing error: " << protocolHandler_.getLastProtocolErrorString(handle_) << ". Closing.");
        close(DisconnectReason::ProtocolError);
        return false; // Stop processing
    }

    // Send any generated Telnet responses via the #950-safe egress path.
    // Local buffer: drop (do not retain) if TLS is not established — there
    // is no member buffer to hold them across the call.
    if (telnetResponses.readableBytes() > 0) {
        GANL_CONN_DEBUG(handle_, "Sending " << telnetResponses.readableBytes()
                  << " bytes of Telnet responses.");
        if (!egressToWire(telnetResponses, /*retainIfTlsNotReady=*/false,
                          "telnet responses")) {
            return false;
        }
        if (encryptedOutput.readableBytes() > 0 && !pendingWriteFlag()) {
            postWrite();
        }
    }

    // Surface protocol state transitions to the session layer, if any were recorded.
    ProtocolState latestState{};
    ProtocolStateChangeFlags changeMask = ProtocolStateChangeNone;
    if (protocolHandler_.consumeStateChanges(handle_, latestState, changeMask) &&
        changeMask != ProtocolStateChangeNone &&
        sessionId_ != InvalidSessionId)
    {
        sessionManager_.onProtocolStateChanged(sessionId_, latestState, changeMask);
    }

    // Check if Telnet negotiation is complete *only if* we are in that state
    if (getState() == ConnectionState::TelnetNegotiating) {
        NegotiationStatus status = protocolHandler_.getNegotiationStatus(handle_);

        switch (status) {
        case NegotiationStatus::Completed:
            GANL_CONN_DEBUG(handle_, "Telnet negotiation COMPLETED successfully.");
            // Do NOT clear applicationInput_ here. With a raw passthrough
            // protocol handler, all bytes are application data and must be
            // delivered to the session manager for processing.
            transitionToState(ConnectionState::Running);
            // Optional: Notify SessionManager to send welcome, etc.
            // sessionManager_.onNegotiationComplete(sessionId_);
            break;

        case NegotiationStatus::Failed:
            GANL_CONN_DEBUG(handle_, "Telnet negotiation FAILED.");
            close(DisconnectReason::ProtocolError);
            return false; // Stop processing

        case NegotiationStatus::InProgress:
        default:
            // Still negotiating, do nothing, wait for more input/events
            GANL_CONN_DEBUG(handle_, "Telnet negotiation still in progress.");
            break;
        }
    } // End if (getState() == ConnectionState::TelnetNegotiating)

    // Pass raw bytes from applicationInput_ directly to the session manager.
    // With a raw passthrough protocol handler, the session manager (TinyMUX)
    // handles all line detection, telnet parsing, and command queuing.
    // Do NOT trim or modify the data — newlines are critical for command detection.
    if (applicationInput_.readableBytes() > 0) {
        size_t nbytes = applicationInput_.readableBytes();
        GANL_CONN_DEBUG(handle_, "Processing " << nbytes << " bytes of application data from protocol handler.");

        std::string rawData = applicationInput_.consumeReadAllAsString();

        if (sessionId_ != InvalidSessionId) {
            GANL_CONN_DEBUG(handle_, "Passing " << rawData.size() << " raw bytes to SessionManager.");
            sessionManager_.onDataReceived(sessionId_, rawData);
        }
    }

    return true; // Continue processing possible if more data arrives later
}

void ConnectionBase::deferClose() {
    drainDeadline_ = std::chrono::steady_clock::now() + kDrainLimit;
    if (sessionId_ != InvalidSessionId) {
        sessionManager_.onConnectionClosing(sessionId_, disconnectReason_);
    }
}

void ConnectionBase::abortDrain() {
    if (closeAfterWriteDrain_ && getState() == ConnectionState::Closing) {
        forceCloseAfterIoFailure();
    }
}

void ConnectionBase::closeNetworkAfterDrain() {
    if (!closeAfterWriteDrain_ || pendingWriteFlag() || encryptedOutput_.readableBytes() > 0) {
        return;
    }

    closeAfterWriteDrain_ = false;
    if (!socketClosed_) {
        GANL_CONN_DEBUG(handle_, "Output drain complete. Requesting network close.");
        networkEngine_.closeConnection(handle_);
        socketClosed_ = true;
    }

    if (!resourcesCleanedUp_) {
        cleanupResources(disconnectReason_);
    }
}

void ConnectionBase::forceCloseAfterIoFailure() {
    // #1855: a write/error while close() deferred teardown for a drain
    // must not re-enter close() — isClosingOrClosed() would return and
    // leave closeAfterWriteDrain_ armed with a dead socket.
    //
    if (getState() == ConnectionState::Closed) {
        GANL_CONN_DEBUG(handle_, "forceCloseAfterIoFailure: already Closed.");
        return;
    }

    if (getState() == ConnectionState::Closing) {
        GANL_CONN_DEBUG(handle_,
            "forceCloseAfterIoFailure: aborting write drain after I/O failure.");
        closeAfterWriteDrain_ = false;
        pendingWrite_ = false;
        encryptedOutput_.clear();
        // Keep disconnectReason_ from the original close() (e.g. UserQuit).
        //
        if (!socketClosed_) {
            networkEngine_.closeConnection(handle_);
            socketClosed_ = true;
        }
        if (!resourcesCleanedUp_) {
            cleanupResources(disconnectReason_);
        }
        return;
    }

    close(DisconnectReason::NetworkError);
}

bool ConnectionBase::processIngressBuffers() {
    IoBuffer& encryptedInput = encryptedInput_;
    IoBuffer& decryptedInput = decryptedInput_;

    if (encryptedInput.readableBytes() == 0) {
        return true;
    }

    bool continueProcessing = true;

    if (useTls_) {
        size_t decryptedBefore = decryptedInput.readableBytes();
        processSecureData();
        if (isClosingOrClosed()) {
            return false;
        }
        continueProcessing =
            (decryptedInput.readableBytes() > decryptedBefore);
    } else {
        size_t copied = encryptedInput.readableBytes();
        decryptedInput.append(encryptedInput.readPtr(), copied);
        encryptedInput.consumeRead(copied);
        continueProcessing = true;
    }

    if (continueProcessing) {
        if (!processProtocolData()) {
            return false;
        }
        if (isClosingOrClosed()) {
            return false;
        }
    }
    return true;
}

// In connection.cpp
void ConnectionBase::handleClose() {
    GANL_CONN_DEBUG(handle_, "handleClose event received. Current State: " << static_cast<int>(getState()));

    // Prevent double cleanup/state transition
    if (getState() == ConnectionState::Closed) {
        GANL_CONN_DEBUG(handle_, "Already in Closed state. Ignoring redundant handleClose event.");
        return;
    }

    // Was the socket still open coming in?  On the graceful path close() has
    // already asked the engine to close (socketClosed_ == true); but the epoll
    // engine's abnormal-close branch (EPOLLERR|EPOLLHUP) emits this event
    // WITHOUT closing the fd, so here socketClosed_ is still false.  Remember
    // that so we can actually close the fd below, after the teardown flush.
    const bool socketStillOpen = !socketClosed_;

    // Mark socket as closed (see close-below; keeps the destructor from also
    // trying to close after we transition to Closed).
    socketClosed_ = true;

    // Check if we need to clean up resources
    if (!resourcesCleanedUp_) {
        // This is a case where handleClose is called without resources being cleaned up already
        GANL_CONN_DEBUG(handle_, "Cleaning up resources in handleClose.");
        if (DisconnectReason::Unknown == disconnectReason_) {
            // Nobody here asked for it, so the network did.
            disconnectReason_ = DisconnectReason::NetworkError;
        }
        cleanupResources(disconnectReason_);
    } else {
        GANL_CONN_DEBUG(handle_, "Resources were already cleaned up. Skipping cleanup in handleClose.");
    }

    // Close the fd if the engine handed us an abnormal-close event without
    // closing it (EPOLLERR|EPOLLHUP path).  Done after cleanupResources() so any
    // final queued output is flushed first (a no-op once the peer is gone).
    // Without this the fd leaked on every RST/hangup: the destructor's close is
    // gated on state != Closed, and we set Closed just below.  closeConnection()
    // is idempotent (it no-ops if the fd is already out of the engine's map),
    // so the graceful path (socketStillOpen == false) is unaffected.
    if (socketStillOpen) {
        GANL_CONN_DEBUG(handle_, "Abnormal-close event; closing fd after flush.");
        networkEngine_.closeConnection(handle_);
    }

    // Transition to the final state after any cleanup
    transitionToState(ConnectionState::Closed);
    GANL_CONN_DEBUG(handle_, "Connection state set to Closed.");

    // The Connection object might be destroyed shortly after this if the SessionManager
    // releases its shared_ptr upon receiving the onConnectionClose notification.
}

void ConnectionBase::handleError(ErrorCode error) {
    GANL_CONN_DEBUG(handle_, "handleError event received. Error: " << error << " (" << networkEngine_.getErrorString(error) << ").");

    // Prevent acting on errors if already closed
    if (getState() == ConnectionState::Closed) {
        GANL_CONN_DEBUG(handle_, "Ignoring error, connection already closed.");
        return;
    }

    // #1855: may be Closing with a drain pending — abort rather than no-op.
    //
    forceCloseAfterIoFailure();
}

// --- Connection Lifecycle & State Machine ---

void ConnectionBase::close(DisconnectReason reason) {
    GANL_CONN_DEBUG(handle_, "close() called with reason: " << static_cast<int>(reason));

    // Prevent multiple close attempts or closing an already closed connection
    if (isClosingOrClosed()) {
        GANL_CONN_DEBUG(handle_, "Connection already closing or closed. Ignoring request.");
        return;
    }

    // 1. Transition to Closing state and record the reason
    transitionToState(ConnectionState::Closing);
    disconnectReason_ = reason;

    // 2. Attempt graceful TLS shutdown (if applicable and established)
    if (useTls_ && secureTransport_ != nullptr && secureTransport_->isEstablished(handle_)) {
        GANL_CONN_DEBUG(handle_, "Attempting graceful TLS shutdown.");
        // Ensure output buffer is clear of app data first? Maybe not necessary.
        TlsResult shutdownResult = secureTransport_->shutdownSession(handle_, encryptedOutput_);
        GANL_CONN_DEBUG(handle_, "TLS shutdownSession result: " << static_cast<int>(shutdownResult)
                  << ". encryptedOutput_ size: " << encryptedOutput_.readableBytes());

        if (shutdownResult == TlsResult::WantWrite || encryptedOutput_.readableBytes() > 0) {
             GANL_CONN_DEBUG(handle_, "TLS shutdown generated data or needs write. Deferring network close until output drains.");
             closeAfterWriteDrain_ = true;
             if (!pendingWrite_ && encryptedOutput_.readableBytes() > 0 && !postWrite()) {
                 GANL_CONN_DEBUG(handle_, "Failed to post deferred shutdown write. Proceeding to immediate network close.");
                 closeAfterWriteDrain_ = false;
             } else {
                 if (pendingWrite_ || encryptedOutput_.readableBytes() > 0) {
                     deferClose();
                     return;
                 }
                 closeAfterWriteDrain_ = false;
             }
        } else if (shutdownResult == TlsResult::Error) {
             GANL_CONN_DEBUG(handle_, "Error during TLS shutdown: " << secureTransport_->getLastTlsErrorString(handle_));
             // Proceed to network close anyway
        }
        // If result is Success or Closed, TLS shutdown is done or already happened.
    }
    else if (encryptedOutput_.readableBytes() > 0)
    {
        // Plaintext (or TLS-not-established) connection with output still
        // queued.  Drain it before closing the socket rather than dropping it
        // (#795): the TLS branch above already defers for its close_notify,
        // but a plaintext close used to skip straight to closeConnection()
        // below, losing any final line / disconnect message queued just
        // before close.  Mirror the TLS deferral: arm closeAfterWriteDrain_,
        // post the write, and let handleWrite -> closeNetworkAfterDrain()
        // finish the close once the buffer empties.
        GANL_CONN_DEBUG(handle_, "Deferring network close until "
            << encryptedOutput_.readableBytes() << " queued bytes drain.");
        closeAfterWriteDrain_ = true;
        if (!pendingWrite_ && !postWrite())
        {
            // Couldn't post the drain write -- fall through to immediate close.
            GANL_CONN_DEBUG(handle_, "Failed to post drain write; closing now.");
            closeAfterWriteDrain_ = false;
        }
        else
        {
            // Write posted (or already pending): defer.
            deferClose();
            return;
        }
    }

    // 3. Request network layer to close the connection if not already closed
    if (!socketClosed_) {
        GANL_CONN_DEBUG(handle_, "Requesting network engine close connection.");
        networkEngine_.closeConnection(handle_);
        socketClosed_ = true;
    } else {
        GANL_CONN_DEBUG(handle_, "Socket already closed. Skipping network engine close request.");
    }

    // 4. Perform resource cleanup if not already done
    if (!resourcesCleanedUp_) {
        cleanupResources(disconnectReason_);
        // cleanupResources will set resourcesCleanedUp_ = true
    } else {
        GANL_CONN_DEBUG(handle_, "Resources already cleaned up. Skipping cleanup.");
    }

    // Note: We intentionally don't transition to Closed state here.
    // That's only done in handleClose which might be triggered by the network engine,
    // or if this connection is destroyed before that happens, the destructor will handle it.
    GANL_CONN_DEBUG(handle_, "Close and cleanup completed. Waiting for possible handleClose event.");
}

void ConnectionBase::startTlsHandshake() {
    if (!useTls_) { // Should not happen if called from initialize correctly
         GANL_CONN_DEBUG(handle_, "ERROR: startTlsHandshake called but TLS is not enabled!");
         close(DisconnectReason::ServerShutdown); // Internal error
         return;
    }

    GANL_CONN_DEBUG(handle_, "Starting TLS handshake sequence.");
    transitionToState(ConnectionState::TlsHandshaking);

    // Create the per-connection TLS context
    if (!secureTransport_->createSessionContext(handle_, true /* isServer */)) {
        std::string err = secureTransport_->getLastTlsErrorString(handle_);
        GANL_CONN_DEBUG(handle_, "Failed to create TLS session context: " << err << ". Closing.");
        ganl::logMessage("TLS[%u] createSessionContext failed: %s", (unsigned)handle_, err.c_str());
        close(DisconnectReason::TlsError);
        return;
    }
    GANL_CONN_DEBUG(handle_, "TLS session context created.");

    // For server-side TLS, the first step often involves the server potentially sending
    // a ServerHello after receiving the ClientHello. Since we haven't received anything yet,
    // we might need to post a read first, or call processIncoming to see if the TLS lib
    // wants to do anything proactively (less common for servers). OpenSSL typically waits for ClientHello.
    // Let's ensure a read is posted.
    if (!postRead()) {
        GANL_CONN_DEBUG(handle_, "Failed to post initial read for TLS handshake. Closing.");
        close(DisconnectReason::NetworkError);
        return;
    }
    GANL_CONN_DEBUG(handle_, "Initial read posted, waiting for ClientHello.");

    // Some TLS implementations might require an initial call to get things going.
    // Let's try calling processIncoming with empty input buffers, maybe it generates initial write data.
    // IoBuffer emptyBuf(0);
    // TlsResult initialResult = secureTransport_->processIncoming(handle_, emptyBuf, emptyBuf, encryptedOutput_);
    // if (encryptedOutput_.readableBytes() > 0 && !pendingWrite_) {
    //    GANL_CONN_DEBUG(handle_, "TLS library generated initial handshake data (" << encryptedOutput_.readableBytes() << " bytes). Posting write.");
    //    postWrite();
    // }
    // Commented out: Most server implementations wait for ClientHello first.
}

void ConnectionBase::continueTlsHandshake() {
    GANL_CONN_DEBUG(handle_, "Continuing TLS Handshake with input data (" << encryptedInput_.readableBytes() << " bytes).");

    // --- Call processIncoming ---
    TlsResult result = secureTransport_->processIncoming(
        handle_, encryptedInput_, decryptedInput_, encryptedOutput_, true);

    GANL_CONN_DEBUG(handle_, "TLS Handshake processIncoming result: " << static_cast<int>(result)
              << ". encryptedInput_ remaining=" << encryptedInput_.readableBytes()
              << ", decryptedInput_ added=" << decryptedInput_.readableBytes()
              << ", encryptedOutput_ added=" << encryptedOutput_.readableBytes());

    // --- Check for Handshake Completion FIRST ---
    // Regardless of WantRead/WantWrite, did the handshake just complete?
    if (getState() == ConnectionState::TlsHandshaking && secureTransport_->isEstablished(handle_)) {
        GANL_CONN_DEBUG(handle_, "TLS handshake COMPLETE! (isEstablished() is true).");
        startTelnetNegotiation(); // Transitions state internally if successful

        // If startTelnetNegotiation failed, the state might be Closing/Closed
        if (isClosingOrClosed()) {
             return; // Stop processing if negotiation start failed
        }

        // Handshake is done.  If this final processIncoming call also yielded
        // early application data, decryptedInput_ now has bytes; the caller
        // (handleRead's tlsProducedData check) sees that growth and runs the
        // protocol layer.  Nothing to signal here — the buffers are the API.
        return;
    }

    // --- If Handshake NOT Complete, Handle TlsResult ---
    switch (result) {
        case TlsResult::Success:
            // Should not happen if isEstablished() was false above, but handle defensively.
            GANL_CONN_DEBUG(handle_, "TLS Result Success, but isEstablished() still false? Handshake likely ongoing.");
            // Check if we need to write handshake response generated during this 'Success' step
            if (encryptedOutput_.readableBytes() > 0 && !pendingWrite_) {
                postWrite();
            }
            break; // Wait for next network event

        case TlsResult::WantRead:
            GANL_CONN_DEBUG(handle_, "TLS handshake needs more data (WantRead).");
            // Ensure read is posted (handleRead will usually do this after we return)
            // if (!pendingRead_) { postRead(); } // Usually redundant
            break; // Stop processing chain

        case TlsResult::WantWrite:
            GANL_CONN_DEBUG(handle_, "TLS handshake needs to write data (WantWrite).");
            if (encryptedOutput_.readableBytes() > 0 && !pendingWrite_) {
                postWrite();
            }
            break; // Stop processing chain

        case TlsResult::Closed: // Should not happen during handshake?
            GANL_CONN_DEBUG(handle_, "TLS session closed unexpectedly during handshake. Closing.");
            ganl::logMessage("TLS[%u] session closed unexpectedly during handshake", (unsigned)handle_);
            close(DisconnectReason::TlsError);
            break;

        case TlsResult::Error:
        default:
        {
            std::string err = secureTransport_->getLastTlsErrorString(handle_);
            GANL_CONN_DEBUG(handle_, "TLS Handshake Error: " << err << ". Closing.");
            ganl::logMessage("TLS[%u] handshake error: %s", (unsigned)handle_, err.c_str());
            close(DisconnectReason::TlsError);
            break;
        }
    }
}

void ConnectionBase::startTelnetNegotiation() {
    GANL_CONN_DEBUG(handle_, "Starting Telnet negotiation.");
    transitionToState(ConnectionState::TelnetNegotiating);

    // Create the per-connection protocol handler context
    if (!protocolHandler_.createProtocolContext(handle_)) {
        GANL_CONN_DEBUG(handle_, "Failed to create protocol context: " << protocolHandler_.getLastProtocolErrorString(handle_) << ". Closing.");
        close(DisconnectReason::ProtocolError);
        return;
    }
    GANL_CONN_DEBUG(handle_, "Protocol context created.");

    // Get initial Telnet options to send from the handler
    IoBuffer telnetOptions(1024);
    protocolHandler_.startNegotiation(handle_, telnetOptions);
    GANL_CONN_DEBUG(handle_, "protocolHandler_.startNegotiation generated " << telnetOptions.readableBytes() << " bytes of options.");

    // Send the initial options via the #950-safe egress path.  TLS callers
    // only reach here after isEstablished(); if that invariant breaks, drop
    // rather than cleartext-egress IAC negotiation bytes.
    if (telnetOptions.readableBytes() > 0) {
         if (!egressToWire(telnetOptions, /*retainIfTlsNotReady=*/false,
                           "initial Telnet options")) {
             return; // TLS error closed the connection
         }
         if (encryptedOutput_.readableBytes() > 0 && !pendingWrite_) {
             postWrite();
         }
    } else {
         GANL_CONN_DEBUG(handle_, "No initial Telnet options to send.");
    }

     // Ensure a read is posted to receive client's Telnet responses (or first command)
     // If called from initialize(non-TLS), postRead wasn't called yet.
     // If called from continueTlsHandshake, postRead might be needed if handshake didn't need read.
     if (!pendingRead_) {
          GANL_CONN_DEBUG(handle_, "Posting read operation to wait for Telnet responses/data.");
          if (!postRead()) {
              GANL_CONN_DEBUG(handle_, "Failed to post read during telnet negotiation start. Closing.");
              close(DisconnectReason::NetworkError);
              return;
          }
     }

     // Check if negotiation is already complete (e.g., RawPassthroughHandler
     // returns Completed immediately). Without this check, the transition to
     // Running only happens in processProtocolData() which requires incoming
     // data — causing welcome text to be delayed until the client sends something.
     if (getState() == ConnectionState::TelnetNegotiating) {
         NegotiationStatus status = protocolHandler_.getNegotiationStatus(handle_);
         if (status == NegotiationStatus::Completed) {
             GANL_CONN_DEBUG(handle_, "Telnet negotiation already complete at start. Transitioning to Running.");
             transitionToState(ConnectionState::Running);
         } else if (status == NegotiationStatus::Failed) {
             GANL_CONN_DEBUG(handle_, "Telnet negotiation failed at start. Closing.");
             close(DisconnectReason::ProtocolError);
         }
     }
}

void ConnectionBase::transitionToState(ConnectionState newState) {
    if (getState() != newState) {
        GANL_CONN_DEBUG(handle_, "Transitioning State: " << static_cast<int>(getState()) << " -> " << static_cast<int>(newState));
        state_ = newState;
    }
}

// --- Network Operations ---

bool ConnectionBase::postRead() {
    if (pendingReadFlag()) {
        GANL_CONN_DEBUG(handle_, "postRead called, but read already pending. Ignoring.");
        return true; // Not an error, just redundant
    }
    if (isClosingOrClosed()) {
        GANL_CONN_DEBUG(handle_, "postRead called, but connection closing/closed. Ignoring.");
        return false;
    }

    // Ensure buffer has space. Use a reasonable chunk size.
    IoBuffer& encryptedInput = encryptedInput_;
    encryptedInput.ensureWritable(4096);
    size_t readSize = encryptedInput.writableBytes();

    if (readSize == 0) {
        // This should ideally not happen if ensureWritable works, but handle defensively.
         close(DisconnectReason::ServerShutdown); // Internal error
         return false;
    }

    GANL_CONN_DEBUG(handle_, "Posting read for up to " << readSize << " bytes into IoBuffer");
    ErrorCode error = 0;
    if (!networkEngine_.postRead(handle_, encryptedInput, error)) {
        // Immediate error posting read
        GANL_CONN_DEBUG(handle_, "Immediate error posting read: " << error << " (" << networkEngine_.getErrorString(error) << ").");
        // Don't set pendingRead_
        // The error should trigger an Error event, which will call handleError -> close.
        // If the network engine *doesn't* guarantee an Error event on immediate failure, we should close here.
        // Assuming Error event *will* be generated.
        return false; // Indicate immediate failure
    }

    pendingRead_ = true;
    return true;
}

bool ConnectionBase::postWrite() {
    if (pendingWriteFlag()) {
         GANL_CONN_DEBUG(handle_, "postWrite called, but write already pending. Ignoring.");
         return true; // Not an error
    }

    IoBuffer& encryptedOutput = encryptedOutput_;
    if (encryptedOutput.readableBytes() == 0) {
         GANL_CONN_DEBUG(handle_, "postWrite called, but encryptedOutput_ is empty. Ignoring.");
         return false;
    }

    // Intentionally gated on Closed, NOT isClosingOrClosed(): a connection in
    // the Closing state must still be able to post writes to drain its
    // remaining output before the socket is closed (closeAfterWriteDrain_ in
    // close()/handleWrite, #795).  Only a fully Closed connection refuses.
    if (getState() == ConnectionState::Closed) {
        GANL_CONN_DEBUG(handle_, "postWrite called, but connection fully closed. Ignoring.");
        return false;
    }

    const char* dataPtr = encryptedOutput.readPtr();
    size_t writeSize = encryptedOutput.readableBytes();

    GANL_CONN_DEBUG(handle_, "Posting write for " << writeSize << " bytes from buffer @" << static_cast<const void*>(dataPtr));
    ErrorCode error = 0;
    if (!networkEngine_.postWrite(handle_, dataPtr, writeSize, error)) {
        // Immediate error posting write
        GANL_CONN_DEBUG(handle_, "Immediate error posting write: " << error << " (" << networkEngine_.getErrorString(error) << ").");
         // Don't set pendingWrite_
         // Assume Error event will be generated by network engine.
        return false; // Indicate immediate failure
    }

    pendingWrite_ = true;
    return true;
}

void ConnectionBase::cleanupResources(DisconnectReason reason) {
    // This function contains the core cleanup logic previously in handleClose.
    // It's non-virtual and safe to call from the destructor or handleClose.
    // It assumes the state is NOT Closed yet, but might be Closing or something else.

    GANL_CONN_DEBUG(handle_, "Performing resource cleanup. Reason: " << static_cast<int>(reason));

    // Check if already cleaned up using the instance flag
    if (resourcesCleanedUp_) {
        GANL_CONN_DEBUG(handle_, "Resources already cleaned up for this connection. Skipping.");
        return;
    }

    // Mark as cleaned up at the beginning to prevent any potential re-entry issues
    resourcesCleanedUp_ = true;

    // Clean up TLS context
    if (useTls_ && secureTransport_ != nullptr) {
        // It's important that destroySessionContext is safe to call even if the context
        // doesn't exist or was already destroyed (idempotent).
        GANL_CONN_DEBUG(handle_, "Destroying TLS session context.");
        secureTransport_->destroySessionContext(handle_);
    }

    // Clean up Protocol context
    // Assume destroyProtocolContext is also idempotent or checks internally.
    GANL_CONN_DEBUG(handle_, "Destroying Protocol context.");
    protocolHandler_.destroyProtocolContext(handle_);

    // Notify the session manager *only if* we still have a valid session ID associated
    // This prevents double notification if cleanupResources is called after handleClose
    // already ran and cleared sessionId_.
    if (sessionId_ != InvalidSessionId) {
        GANL_CONN_DEBUG(handle_, "Notifying SessionManager of close for SessionId: " << sessionId_ << " Reason: " << static_cast<int>(reason));
        sessionManager_.onConnectionClose(sessionId_, reason);
        // Mark session ID as invalid *immediately* after notification to prevent re-entry
        sessionId_ = InvalidSessionId;
    }
    else {
        GANL_CONN_DEBUG(handle_, "Session ID already invalid or cleanup called previously. Skipping SessionManager notification.");
    }

    GANL_CONN_DEBUG(handle_, "Resource cleanup finished.");
}

// --- Accessors ---

std::string ConnectionBase::getRemoteAddress() const {
    // Cache this? Network engine call might be expensive.
    // For now, call directly.
    return networkEngine_.getRemoteAddress(handle_);
}

// --- ReadinessConnection Implementation ---

ReadinessConnection::ReadinessConnection(ConnectionHandle handle, NetworkEngine& engine,
    SecureTransport* secureTransport,
    ProtocolHandler& protocolHandler,
    SessionManager& sessionManager)
    // Call the base class constructor to initialize common members
    : ConnectionBase(handle, engine, secureTransport, protocolHandler, sessionManager)
{
    // Constructor body can be empty if no ReadinessConnection-specific initialization needed
    GANL_CONN_DEBUG(handle_, "ReadinessConnection Constructed."); // Use a base class macro or similar
}

ReadinessConnection::~ReadinessConnection() {
    // Destructor body can be empty if no ReadinessConnection-specific cleanup needed
    // Base class destructor handles common cleanup.
    GANL_CONN_DEBUG(handle_, "ReadinessConnection Destructed.");
}

void ReadinessConnection::handleRead(size_t bytesTransferred)
{
    GANL_CONN_DEBUG(handle_, "handleRead event. Bytes from event: " << bytesTransferred << ".");
    pendingReadFlag() = false; // An event arrived, so no longer pending in the engine's view

    bool success = false;
    bool needsClose = false;
    DisconnectReason closeReason = DisconnectReason::NetworkError; // Default reason

    // --- Select / Epoll / Kqueue / Readiness Model Logic ---
    GANL_CONN_DEBUG(handle_, "Readiness event. Attempting reads...");
    bool potentialEOF = false;
    bool readError = false;
    SocketReturnType totalBytesReadInCall = 0;
    std::string lastErrorString;

    IoBuffer& encryptedInput = getEncryptedInputBuffer();
    IoBuffer& encryptedOutput = getEncryptedOutputBuffer();

    // #1856: still drain to EAGAIN (required for EPOLLET), but never stage
    // an unbounded socket drain before processing.  Cap read chunks, feed
    // TLS/protocol after each chunk, and close if encrypted ingress exceeds
    // kMaxEncryptedIngress.
    //
    while (true) {
        if (encryptedInput.readableBytes() >= kMaxEncryptedIngress) {
            lastErrorString = "Encrypted ingress high-water exceeded";
            GANL_CONN_DEBUG(handle_, "Error: " << lastErrorString
                << " (" << encryptedInput.readableBytes() << " bytes)");
            readError = true;
            break;
        }

        const size_t room = kMaxEncryptedIngress - encryptedInput.readableBytes();
        const size_t want = (room < kMaxReadChunk) ? room : kMaxReadChunk;
        if (want == 0) {
            lastErrorString = "Encrypted ingress high-water exceeded";
            readError = true;
            break;
        }

        try {
            encryptedInput.ensureWritable(want);
        } catch (const std::exception& ex) {
            lastErrorString = std::string("ensureWritable failed: ") + ex.what();
            GANL_CONN_DEBUG(handle_, "Error: " << lastErrorString);
            readError = true;
            break;
        }

        size_t readSize = encryptedInput.writableBytes();
        if (readSize > want) {
            readSize = want;
        }
        char* bufferPtr = encryptedInput.writePtr();
#ifdef _WIN32
        SOCKET fd = static_cast<SOCKET>(handle_);
#else
        int fd = static_cast<int>(handle_);
#endif

        if (readSize == 0) {
            lastErrorString = "Read buffer has zero writable space";
            GANL_CONN_DEBUG(handle_, "Error: " << lastErrorString);
            readError = true;
            break;
        }

        SocketReturnType bytesReadThisOp = GANL_READ(fd, bufferPtr, readSize);

        if (bytesReadThisOp > 0) {
            encryptedInput.commitWrite(bytesReadThisOp);
            totalBytesReadInCall += bytesReadThisOp;
            // Process inside the drain loop so the buffer cannot grow to the
            // IoBuffer 1 GiB backstop before TLS/protocol see anything.
            //
            if (!processIngressBuffers()) {
                return;
            }
        }
        else if (bytesReadThisOp == 0) {
            // read()/recv() returning 0 is EOF (peer closed), distinct from
            // EAGAIN below. Flag it and stop reading; the post-loop logic
            // transitions the connection into Closing.
            potentialEOF = true;
            break;
        }
        else { // < 0
#ifdef _WIN32
            ErrorCode error = GANL_LAST_ERROR();
            if (error == GANL_WOULDBLOCK) { break; } // Normal exit for readiness
            else if (error == GANL_INTR) { continue; }
            else { lastErrorString = "Socket Read failed: " + networkEngine_.getErrorString(error); readError = true; break; }
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK) { break; } // Normal exit for readiness
            else if (errno == EINTR) { continue; }
            else { lastErrorString = "::read failed: " + std::string(strerror(errno)); readError = true; break; }
#endif
        }
    } // End Readiness read loop

    // Evaluate the outcome once the loop has stopped. This must live OUTSIDE the
    // loop: every terminating path above (EOF, error, EAGAIN) uses break, so
    // running this inside the loop skipped it on exactly the iterations that
    // matter — leaving an EOF or error connection half-open with postWrite()
    // still reachable.
    GANL_CONN_DEBUG(handle_, "Readiness read loop finished. Total read: " << totalBytesReadInCall
        << ", EOF=" << potentialEOF << ", Error=" << readError);

    if (readError) {
        needsClose = true;
        closeReason = DisconnectReason::NetworkError;
        success = false;
    }
    else if (potentialEOF) {
        // The client is gone, and so is what it sent but has not run yet.
        //
        needsClose = true;
        closeReason = DisconnectReason::NetworkError;
        success = true; // EOF is not a processing error itself
    }
    else {
        success = true; // Read attempts finished normally (hit EAGAIN or read some data)
    }

    if (needsClose) {
        // Prefer force path if we were already Closing (unusual on read).
        //
        if (getState() == ConnectionState::Closing) {
            forceCloseAfterIoFailure();
        } else {
            close(closeReason);
        }
        return;
    }

    // Residual incomplete TLS record may remain after the per-chunk process.
    //
    if (success && encryptedInput.readableBytes() > 0) {
        if (!processIngressBuffers()) {
            return;
        }
    }
    else if (success) {
        GANL_CONN_DEBUG(handle_, "Read successful but no residual data in buffer.");
    }

    // Final check: If processing generated output, trigger a write
    if (!isClosingOrClosed()) {
        if (encryptedOutput.readableBytes() > 0 && !pendingWriteFlag()) {
            GANL_CONN_DEBUG(handle_, "Data found in encryptedOutput_ after read processing. Posting write.");
            postWrite();
        }
    }
}

void ReadinessConnection::handleWrite(size_t bytesTransferred)
{
    GANL_CONN_DEBUG(handle_, "handleWrite event. Bytes from event: " << bytesTransferred << ".");
    pendingWriteFlag() = false; // Event arrived, no longer pending in engine's view

    // Get reference to output buffer
    IoBuffer& encryptedOutput = getEncryptedOutputBuffer();

    // --- Select / Epoll / Kqueue / Readiness Model Logic ---
    GANL_CONN_DEBUG(handle_, "Readiness event (Write Ready). Trying to write remaining "
        << encryptedOutput.readableBytes() << " bytes.");

    if (encryptedOutput.readableBytes() == 0) {
        GANL_CONN_DEBUG(handle_, "Readiness Write event, but encryptedOutput_ is empty. False trigger or race condition?");
        // No need to do anything since there's no data to write
        // The network engine will automatically unregister write interest after this call
        return;
    }

    SocketReturnType totalBytesWrittenInCall = 0;
    bool socketBufferFull = false;
    std::string lastErrorString;

    // Loop: write until buffer empty or EAGAIN/EWOULDBLOCK
    while (encryptedOutput.readableBytes() > 0) {
        const char* dataPtr = encryptedOutput.readPtr();
        size_t dataSize = encryptedOutput.readableBytes();
#ifdef _WIN32
        SOCKET fd = static_cast<SOCKET>(handle_);
#else
        int fd = static_cast<int>(handle_);
#endif

        SocketReturnType bytesWrittenThisOp = GANL_WRITE(fd, dataPtr, dataSize);

        if (bytesWrittenThisOp > 0) {
            encryptedOutput.consumeRead(bytesWrittenThisOp);
            totalBytesWrittenInCall += bytesWrittenThisOp;
        }
        else if (bytesWrittenThisOp == 0) {
            lastErrorString = "::write returned 0";
            GANL_CONN_DEBUG(handle_, "Error: " << lastErrorString);
            forceCloseAfterIoFailure();
            return;
        }
        else { // < 0
#ifdef _WIN32
            ErrorCode error = GANL_LAST_ERROR();
            if (error == GANL_WOULDBLOCK) { socketBufferFull = true; break; }
            else if (error == GANL_INTR) { continue; }
            else {
                lastErrorString = "Socket Write failed: "
                    + networkEngine_.getErrorString(error);
                forceCloseAfterIoFailure();
                return;
            }
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK) { socketBufferFull = true; break; }
            else if (errno == EINTR) { continue; }
            else {
                lastErrorString = "::write failed: " + std::string(strerror(errno));
                forceCloseAfterIoFailure();
                return;
            }
#endif
        }
    } // end while readiness write loop

    GANL_CONN_DEBUG(handle_, "Readiness write loop finished. Total written: " << totalBytesWrittenInCall
        << ", SocketFull=" << socketBufferFull << ", Remaining=" << encryptedOutput.readableBytes());

    // If we couldn't write everything because the socket buffer was full,
    // we need to re-register write interest to receive another write event when ready
    if (encryptedOutput.readableBytes() > 0 && socketBufferFull) {
        GANL_CONN_DEBUG(handle_, "Data remains and socket buffer was full. Re-registering write interest.");
        if (!pendingWriteFlag()) {
            ErrorCode error = 0;
            // According to the NetworkEngine interface, postWrite registers write interest
            // The first parameter (handle_) specifies which connection needs write interest
            // The data and length parameters aren't used by readiness-based engines for interest registration
            if (!networkEngine_.postWrite(handle_, nullptr, 0, error)) {
                GANL_CONN_DEBUG(handle_, "Failed to re-register write interest: " << networkEngine_.getErrorString(error));
            } else {
                pendingWriteFlag() = true;
            }
        }
        return;
    }
    // No need to explicitly unregister write interest when buffer is empty
    // The network engine will automatically unregister write interest after this call
    // based on the return from handleWrite
    closeNetworkAfterDrain();
}

// --- CompletionConnection Implementation ---

CompletionConnection::CompletionConnection(ConnectionHandle handle, NetworkEngine& engine,
    SecureTransport* secureTransport,
    ProtocolHandler& protocolHandler,
    SessionManager& sessionManager)
    // Call the base class constructor to initialize common members
    : ConnectionBase(handle, engine, secureTransport, protocolHandler, sessionManager)
{
    // Constructor body can be empty if no CompletionConnection-specific initialization needed
    GANL_CONN_DEBUG(handle_, "CompletionConnection Constructed.");
}

CompletionConnection::~CompletionConnection() {
    // Destructor body can be empty if no CompletionConnection-specific cleanup needed
    // Base class destructor handles common cleanup.
    GANL_CONN_DEBUG(handle_, "CompletionConnection Destructed.");
}

void CompletionConnection::handleRead(size_t bytesTransferred)
{
    GANL_CONN_DEBUG(handle_, "handleRead event. Bytes from event: " << bytesTransferred << ".");
    pendingReadFlag() = false; // An event arrived, so no longer pending in the engine's view

    bool success = false;
    bool needsClose = false;
    DisconnectReason closeReason = DisconnectReason::NetworkError; // Default reason

    // Get references to buffers
    IoBuffer& encryptedInput = getEncryptedInputBuffer();
    IoBuffer& decryptedInput = getDecryptedInputBuffer();
    IoBuffer& encryptedOutput = getEncryptedOutputBuffer();

    // --- IOCP / Completion Model Logic ---
    if (bytesTransferred == 0) {
        // Read operation completed with 0 bytes -> Graceful close by peer
        GANL_CONN_DEBUG(handle_, "IOCP Read completed with 0 bytes (EOF).");
        needsClose = true;
        closeReason = DisconnectReason::UserQuit; // Standard EOF reason
        success = true; // The operation itself succeeded (in reporting EOF)
    }
    else {
        // Read operation completed with data
        GANL_CONN_DEBUG(handle_, "IOCP Read completed with " << bytesTransferred << " bytes.");
        // Commit the data received from this specific completion event
        if (bytesTransferred <= encryptedInput.writableBytes()) {
            encryptedInput.commitWrite(bytesTransferred);
            success = true; // Successfully committed data
        }
        else {
            // Error: IOCP reported more bytes than buffer space - should not happen if postRead is correct
            needsClose = true;
            closeReason = DisconnectReason::NetworkError;
            success = false; // Indicate processing failure
        }
    }
    // Note: No read loop needed for IOCP.

    // --- Common Processing After Read Attempt ---
    if (needsClose) {
        close(closeReason); // Close the connection
        return;             // Stop processing
    }

    // Only proceed if the read operation itself was okay (success=true) AND we have data
    if (success && encryptedInput.readableBytes() > 0) {
        // Data processing pipeline (TLS -> Protocol -> Application)
        bool continueProcessing = true;
        bool tlsProducedData = false;

        // 1. TLS Layer
        if (isTlsEnabled()) {
            size_t decryptedBefore = decryptedInput.readableBytes();
            processSecureData(); // Process data now in encryptedInput_
            // The buffers are the API: continue to the protocol layer exactly
            // when TLS produced plaintext.  On WantRead/WantWrite there is
            // nothing to process; on fatal results processSecureData already
            // closed the connection.
            tlsProducedData = (decryptedInput.readableBytes() > decryptedBefore);
            continueProcessing = tlsProducedData;
        }
        else {
            // Non-TLS: Copy data directly
            size_t copied = encryptedInput.readableBytes();
            if (copied > 0) {
                decryptedInput.append(encryptedInput.readPtr(), copied);
                encryptedInput.consumeRead(copied);
                tlsProducedData = true;
                continueProcessing = true;
            }
        }

        // 2. Protocol Layer
        if (continueProcessing) {
            bool protocolOk = processProtocolData();
            // If protocolOk is false, processProtocolData should have called close()
        }
    }
    else if (success) {
        GANL_CONN_DEBUG(handle_, "Read successful but no new data in buffer (or IOCP reported data but commit failed?).");
    }
    // Note: If success is false, we already returned after calling close().

    // After processing a completion, we MUST post the next read
    // unless we are closing.
    if (!isClosingOrClosed()) {
        GANL_CONN_DEBUG(handle_, "IOCP: Posting next read.");
        if (!postRead()) {
            GANL_CONN_DEBUG(handle_, "IOCP: Failed to post subsequent read. Closing.");
            close(DisconnectReason::NetworkError);
            return; // Stop processing
        }
    }
    // --- Readiness model does NOT re-post read here ---

    // Final check: If processing generated output, trigger a write
    if (!isClosingOrClosed()) {
        if (encryptedOutput.readableBytes() > 0 && !pendingWriteFlag()) {
            GANL_CONN_DEBUG(handle_, "Data found in encryptedOutput_ after read processing. Posting write.");
            postWrite();
        }
    }
}

void CompletionConnection::handleWrite(size_t bytesTransferred)
{
    GANL_CONN_DEBUG(handle_, "handleWrite event. Bytes from event: " << bytesTransferred << ".");
    pendingWriteFlag() = false; // Event arrived, no longer pending in engine's view

    // Get reference to output buffer
    IoBuffer& encryptedOutput = getEncryptedOutputBuffer();

    // --- IOCP / Completion Model Logic ---
    GANL_CONN_DEBUG(handle_, "IOCP Write completed. Bytes transferred: " << bytesTransferred);

    // Consume the bytes that were successfully sent in the *completed* operation
    if (bytesTransferred > encryptedOutput.readableBytes()) {
        GANL_CONN_DEBUG(handle_, "WARNING: IOCP Write completion transferred (" << bytesTransferred
            << ") more bytes than in buffer (" << encryptedOutput.readableBytes() << "). Consuming all readable.");
        encryptedOutput.consumeRead(encryptedOutput.readableBytes());
    }
    else {
        encryptedOutput.consumeRead(bytesTransferred);
    }
    GANL_CONN_DEBUG(handle_, "Consumed " << bytesTransferred << " bytes. encryptedOutput_ remaining: " << encryptedOutput.readableBytes());

    // If more data remains in our buffer, post the *next* asynchronous write
    if (encryptedOutput.readableBytes() > 0) {
        GANL_CONN_DEBUG(handle_, "IOCP: More data to send. Posting next write.");
        if (!postWrite()) {
            GANL_CONN_DEBUG(handle_, "IOCP: Failed to post subsequent write. Closing.");
            // #1855: may be mid-drain Closing.
            //
            forceCloseAfterIoFailure();
            return;
        }
    }
    else {
        GANL_CONN_DEBUG(handle_, "IOCP: Write complete. No further data to send for now.");
        closeNetworkAfterDrain();
    }
}

// --- Factory ---

// static
std::shared_ptr<ConnectionBase> ConnectionFactory::createConnection(
    ConnectionHandle handle,
    NetworkEngine& engine,
    SecureTransport* secureTransport, // Can be nullptr
    ProtocolHandler& protocolHandler,
    SessionManager& sessionManager) {

    IoModel model = engine.getIoModelType();
    if (model == IoModel::Completion) {
        return std::make_shared<CompletionConnection>(handle, engine, secureTransport, protocolHandler, sessionManager);
    }
    else if (model == IoModel::Readiness) {
        return std::make_shared<ReadinessConnection>(handle, engine, secureTransport, protocolHandler, sessionManager);
    }
    else {
        // Handle error - Unknown model
        return nullptr;
    }
}

} // namespace ganl
