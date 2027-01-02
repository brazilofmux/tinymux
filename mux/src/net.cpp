/*! \file net.cpp
 * \brief Connection management and driver-side networking routines.
 *
 * This file contains the connection accessor layer, I/O queuing,
 * login processing, and other driver-side networking routines.
 * Engine-facing session semantics are in session.cpp.
 */

#include "copyright.h"
#include "autoconf.h"
#include "config.h"
#include "externs.h"
#include "interface.h"
#include "websocket.h"
#include "sqlite_backend.h"
#include "modules.h"
#include "driverstate.h"
#include "driver_log.h"
#include "driver_bridge.h"
#include "ganl_adapter.h"
#include "mux_table.h"

extern "C" {
#include "color_ops.h"
}
using namespace std;

NAMETAB default_charset_nametab[] =
{
    {T("ascii"),           5,       0,     CHARSET_ASCII},
    {T("oem"),             3,       0,     CHARSET_CP437},
    {T("cp437"),           5,       0,     CHARSET_CP437},
    {T("latin-1"),         7,       0,     CHARSET_LATIN1},
    {T("latin-2"),         7,       0,     CHARSET_LATIN2},
    {T("iso8859-1"),       9,       0,     CHARSET_LATIN1},
    {T("iso8859-2"),       9,       0,     CHARSET_LATIN2},
    { nullptr,     0,       0,     0}
};

/* ---------------------------------------------------------------------------
 * make_portlist: Make a list of ports for PORTS().
 */

struct portlist_context
{
    ITL *pitl;
};

static void portlist_callback(DESC *d, void *ctx)
{
    portlist_context *pc = static_cast<portlist_context *>(ctx);
    ItemToList_AddInteger64(pc->pitl, d->socket);
}

void make_portlist(dbref player, dbref target, UTF8 *buff, UTF8 **bufc)
{
    UNUSED_PARAMETER(player);

    ITL itl;
    ItemToList_Init(&itl, buff, bufc);

    portlist_context ctx = { &itl };
    for_each_player_desc(target, portlist_callback, &ctx);
    ItemToList_Final(&itl);
}







/* ---------------------------------------------------------------------------

/* ---------------------------------------------------------------------------
 * clearstrings: clear out prefix and suffix strings
 */

void clearstrings(DESC *d)
{
    if (d->output_prefix)
    {
        free_lbuf(d->output_prefix);
        d->output_prefix = nullptr;
    }

    if (d->output_suffix)
    {
        free_lbuf(d->output_suffix);
        d->output_suffix = nullptr;
    }
}

/*! \brief Add text to the output queue of the indicated network descriptor
 *         without questions.
 *
 * This is private, lower-level helper function for adding a buffer to the
 * output queue. Unlike queue_write_LEN(), it does not attempt to control or
 * manage the output side of the network layer. It only changes the output
 * queue to include the requested buffer.  The only function that should
 * call this function is queue_write_LEN().
 *
 * \param d         Network descriptor state.
 * \param b         buffer to add to the output queue.
 * \param n         Number of bytes in buffer, b, to add to the output queue.
 * \return          None.
 */

static void add_to_output_queue(DESC *d, const UTF8 *b, size_t n)
{
    d->output_queue.emplace_back(reinterpret_cast<const char *>(b), n);
}

// Count output that was dropped.  Somebody who does not read can lose a lot of
// it, so write to the log only when the total reaches another power of two.
//
void lose_output(DESC *d, size_t nchars)
{
    const size_t before = d->output_lost;
    d->output_lost += nchars;
    if ((before ^ d->output_lost) <= before)
    {
        // The highest bit is the same.
        //
        return;
    }

    STARTLOG(LOG_NET, "NET", "WRITE");
    UTF8 *buf = alloc_lbuf("lose_output.LOG");
    mux_sprintf(buf, LBUF_SIZE, T("[%llu/%s] Output buffer overflow, %llu chars discarded so far by "),
        static_cast<unsigned long long>(d->socket), d->addr,
        static_cast<unsigned long long>(d->output_lost));
    g_pILog->log_text(buf);
    free_lbuf(buf);
    if (d->flags & DS_CONNECTED)
    {
        g_pILog->log_name(d->player);
    }
    ENDLOG;
}

/*! \brief Add text to the output queue of the indicated network descriptor.
 *
 * This is the network output interface available to the rest of the server.
 * Above this point, we would typically find the Telnet negotiation, encoding,
 * and parsing layer.  Below this point, there exists only input and output
 * byte streams which may or may not use multi-threaded access to the network,
 * may or may not use SSL, and must be resilient to platform interface
 * concerns, abuse from the network, and the mis-match in flow rates between
 * inside and outside.
 *
 * Since the network layer is necessarily dealing intimately with the outside,
 * it necessarily has some hysteresis built into it so that on average, it's
 * attention is spent on useful things, and postponable things are postponed.
 *
 * \param d         Network descriptor state.
 * \param b         buffer to add to the output queue.
 * \param n         Number of bytes in buffer, b, to add to the output queue.
 * \return          None.
 */

void queue_write_LEN(DESC *d, const UTF8 *b, size_t n)
{
    if (0 == n)
    {
        return;
    }

    // If the output queue has grown past output_limit, flush it into GANL's
    // internal buffers before appending more.  That takes everything, unless
    // the client has stopped reading.
    //
    // #1134: match WS path — output_limit <= 0 means unset/unlimited
    // (skip drop-oldest).  Casting 0 or negative to size_t was wrong:
    // 0 forced flush every write; negative became huge and never dropped.
    //
    if (g_dc.output_limit > 0)
    {
        if (static_cast<size_t>(g_dc.output_limit) < d->output_size + n)
        {
            process_output(d, false);
        }

        while (  static_cast<size_t>(g_dc.output_limit) < d->output_size + n
              && !d->output_queue.empty())
        {
            // Drop the oldest entry to make room.
            //
            const size_t nchars = d->output_queue.front().size();

            d->output_size -= nchars;
            lose_output(d, nchars);
            d->output_queue.pop_front();
        }
    }

    if (d->flags & DS_WEBSOCKET)
    {
        // Wrap in a WebSocket text frame.  ws_queue_frame handles
        // pushing to d->output_queue and updating d->output_size.
        //
        ws_queue_frame(d, reinterpret_cast<const uint8_t *>(b), n);
        d->output_tot += n;
    }
    else
    {
        // Append the request to the end of the output queue for later
        // transmission.
        //
        add_to_output_queue(d, b, n);
        d->output_size += n;
        d->output_tot += n;
    }
}

void queue_write(DESC *d, const UTF8 *b)
{
    queue_write_LEN(d, b, strlen(reinterpret_cast<const char *>(b)));
}

static std::string encode_iac(const UTF8 *szString)
{
    std::string encoded;
    const UTF8 *pString = szString;
    if (!pString)
    {
        return encoded;
    }

    const size_t input_len = strlen(reinterpret_cast<const char *>(szString));
    encoded.reserve(input_len);

    while (*pString)
    {
        const UTF8 *p = reinterpret_cast<const UTF8 *>(strchr(reinterpret_cast<const char *>(pString), NVT_IAC));
        if (!p)
        {
            encoded.append(reinterpret_cast<const char *>(pString));
            break;
        }

        size_t n = p - pString + 1;
        encoded.append(reinterpret_cast<const char *>(pString), n);
        encoded.push_back(static_cast<char>(NVT_IAC));
        pString += n;
    }

    return encoded;
}

void queue_string(DESC *d, const UTF8 *s)
{
    // thread_local so the color-render scratch is per-thread when the
    // evaluator moves off the single-thread model. Keeps the zero-
    // allocation hot-path behavior of the old `static` buffer.
    thread_local UTF8 co_buf[2*LBUF_SIZE];

    const UTF8 *p;
    if (  (d->flags & DS_CONNECTED)
       && (drv_Flags(d->player, FLAG_WORD2) & ANSI))
    {
        if (drv_Flags(d->player, FLAG_WORD2) & HTML)
        {
            co_render_html(co_buf, s, strlen(reinterpret_cast<const char *>(s)));
            p = co_buf;
        }
        else if (drv_Flags(d->player, FLAG_WORD2) & TRUECOLOR)
        {
            co_render_truecolor(co_buf, s, strlen(reinterpret_cast<const char *>(s)),
                (drv_Flags(d->player, FLAG_WORD2) & NOBLEED) != 0,
                g_no_flash ? 1 : 0);
            p = co_buf;
        }
        else if (drv_Flags(d->player, FLAG_WORD2) & COLOR256)
        {
            co_render_ansi256(co_buf, s, strlen(reinterpret_cast<const char *>(s)),
                (drv_Flags(d->player, FLAG_WORD2) & NOBLEED) != 0,
                g_no_flash ? 1 : 0);
            p = co_buf;
        }
        else
        {
            co_render_ansi16(co_buf, s, strlen(reinterpret_cast<const char *>(s)),
                (drv_Flags(d->player, FLAG_WORD2) & NOBLEED) != 0,
                g_no_flash ? 1 : 0);
            p = co_buf;
        }
    }
    else
    {
        p = strip_color(s);
    }

    const UTF8 *q;
    if (CHARSET_UTF8 == d->encoding)
    {
        q = p;
    }
    else
    {
        if (CHARSET_LATIN1 == d->encoding)
        {
            q = ConvertToLatin1(p);
        }
        else if (CHARSET_LATIN2 == d->encoding)
        {
            q = ConvertToLatin2(p);
        }
        else if (CHARSET_CP437 == d->encoding)
        {
            q = ConvertToCp437(p);
        }
        else // if (CHARSET_ASCII == d->encoding)
        {
            q = ConvertToAscii(p);
        }
    }

    // WebSocket connections don't use telnet IAC encoding.
    //
    if (!(d->flags & DS_WEBSOCKET))
    {
        std::string encoded = encode_iac(q);
        queue_write_LEN(d, reinterpret_cast<const UTF8 *>(encoded.data()), encoded.size());
    }
    else
    {
        queue_write(d, q);
    }
}


void init_desc(DESC *d)
{
    new (&d->output_queue) std::deque<std::string>();
    new (&d->input_queue) std::deque<std::string>();
}

void destroy_desc(DESC *d)
{
    if (d->ws)
    {
        delete d->ws;
        d->ws = nullptr;
    }
    d->output_queue.~deque();
    d->input_queue.~deque();
}

void freeqs(DESC *d)
{
    d->output_queue.clear();
    d->output_size = 0;

    d->input_queue.clear();
    d->input_size = 0;
    d->input_throttled = false;

    if (d->raw_input_buf)
    {
        free_lbuf(d->raw_input_buf);
    }
    d->raw_input_buf = nullptr;

    d->raw_input_at = nullptr;
    d->nOption = 0;
    d->raw_input_state    = NVT_IS_NORMAL;
    for (int i = 0; i < 256; i++)
    {
        d->nvt_him_state[i] = OPTION_NO;
    }
    for (int i = 0; i < 256; i++)
    {
        d->nvt_us_state[i] = OPTION_NO;
    }
    if (d->ttype)
    {
        MEMFREE(d->ttype);
        d->ttype = nullptr;
    }
    d->height = 24;
    d->width = 78;
    d->charset_request_pending = false;
    // #1126: clear residual GMCP enablement from pooled DESCs.
    //
    d->gmcp_enabled = false;
    d->sbOverflow = false;                  // #1131
}

/* ---------------------------------------------------------------------------
 * desc_addhash: Add a net descriptor to its player hash list.
 */

void desc_addhash(DESC *d)
{
    dbref player = d->player;
    g_dbref_to_descriptors_map.insert(make_pair(player, d));
}

/* ---------------------------------------------------------------------------
 * desc_delhash: Remove a net descriptor from its player hash list.
 */

static void desc_delhash(const DESC *d)
{
    const dbref player = d->player;
    const auto range = g_dbref_to_descriptors_map.equal_range(player);

    for (auto it = range.first; it != range.second; ++it) {
        if (it->second == d) {
            g_dbref_to_descriptors_map.erase(it);
            return;
        }
    }
}

void welcome_user(DESC *d)
{
    if (g_access_list.isRegistered(&d->address))
    {
        fcache_dump(d, FC_CONN_REG);
    }
    else
    {
        fcache_dump(d, FC_CONN);
    }
}

void save_command(DESC *d, const UTF8 *cmd, size_t len)
{
    bool was_empty = d->input_queue.empty();

    // Choke-point defense for #1818/#1819: telnet never Accept-Lines empty
    // buffers, and WebSocket already drops empties / oversize in
    // ws_enqueue_command.  Keep the same rules here so any future caller
    // cannot reintroduce free queue nodes (qlen==0) or LBUF-overflowing
    // command strings.
    //
    if (0 == len || nullptr == cmd)
    {
        return;
    }
    if (d->flags & DS_CLOSING)
    {
        return;
    }
    if (len > static_cast<size_t>(LBUF_SIZE - 1))
    {
        len = static_cast<size_t>(LBUF_SIZE - 1);
    }

    // Normalize to NFC before queuing (never expands the string), so the
    // enqueued length below matches what net.cpp decrements on dequeue.
    const UTF8 *qtext = cmd;
    size_t qlen = len;
    LBuf nfc_buf = LBuf_Src("save_command");
    if (  CHARSET_UTF8 == d->encoding
       && !utf8_is_nfc(cmd, len))
    {
        size_t nNfc;
        utf8_normalize_nfc(cmd, len, nfc_buf, LBUF_SIZE - 1, &nNfc);
        nfc_buf[nNfc] = '\0';
        qtext = nfc_buf.get();
        qlen = nNfc;
        if (0 == qlen)
        {
            return;
        }
    }

    // Input backlog cap (per connection): pending input commands hold memory
    // and, on a single-threaded server, a flood arriving faster than the
    // per-connection command quota drains it starves the whole loop.  Cap the
    // queued bytes; excess input is dropped (best-effort — commands are not
    // guaranteed to execute).  input_size is owned here per-line so it stays
    // exactly in step with the net.cpp dequeue decrement (cmd.size()).
    // Hysteresis on input_throttled keeps a flood from spamming the log
    // (which would just move the amplification into logging).
    if (  0 < g_dc.input_limit
       && static_cast<size_t>(g_dc.input_limit) < d->input_size + qlen)
    {
        d->input_lost += qlen;
        if (!d->input_throttled)
        {
            d->input_throttled = true;
            STARTLOG(LOG_NET, "NET", "READ");
            UTF8 *buf = alloc_lbuf("save_command.LOG");
            mux_sprintf(buf, LBUF_SIZE,
                T("[%llu/%s] Input backlog limit (%d) reached; dropping input from "),
                static_cast<unsigned long long>(d->socket), d->addr, g_dc.input_limit);
            g_pILog->log_text(buf);
            free_lbuf(buf);
            if (d->flags & DS_CONNECTED)
            {
                g_pILog->log_name(d->player);
            }
            ENDLOG;
        }
        return;
    }

    d->input_queue.emplace_back(reinterpret_cast<const char *>(qtext), qlen);
    d->input_size += qlen;

    if (was_empty)
    {
        // We have added our first command to an empty queue. Go process it later.
        //
        drv_DeferImmediateTask(PRIORITY_SYSTEM, Task_ProcessCommand, d, 0);
    }
}

static void set_userstring(UTF8 **userstring, const UTF8 *command)
{
    while (mux_isspace(*command))
    {
        command++;
    }

    if (!*command)
    {
        if (*userstring != nullptr)
        {
            free_lbuf(*userstring);
            *userstring = nullptr;
        }
    }
    else
    {
        if (*userstring == nullptr)
        {
            *userstring = alloc_lbuf("set_userstring");
        }
        mux_strncpy(*userstring, command, LBUF_SIZE-1);
    }
}

static void parse_connect(const UTF8 *msg, UTF8 command[LBUF_SIZE], UTF8 user[LBUF_SIZE], UTF8 pass[LBUF_SIZE])
{
    size_t nmsg = strlen(reinterpret_cast<const char *>(msg));
    size_t i = 0;
    if (nmsg > MBUF_SIZE)
    {
        *command = '\0';
        *user = '\0';
        *pass = '\0';
        return;
    }
    while (  i < nmsg
          && mux_isspace(msg[i]))
    {
        i++;
    }
    UTF8 *p = command;
    while (  i < nmsg
          && !mux_isspace(msg[i]))
    {
        safe_copy_chr_ascii(msg[i], command, &p, LBUF_SIZE-1);
        i++;
    }
    *p = '\0';

    while (  i < nmsg
          && mux_isspace(msg[i]))
    {
        i++;
    }
    p = user;
    if (  g_dc.name_spaces
       && i < nmsg
       && msg[i] == '\"')
    {
        for (; i < nmsg && (msg[i] == '\"' || mux_isspace(msg[i])); i++)
        {
            // Nothing.
        }
        while (  i < nmsg
              && msg[i] != '\"')
        {
            while (  i < nmsg
                  && !mux_isspace(msg[i])
                  && msg[i] != '\"')
            {
                safe_copy_chr_ascii(msg[i], user, &p, LBUF_SIZE-1);
                i++;
            }

            if (  nmsg <= i
               || msg[i] == '\"')
            {
                break;
            }

            while (  i < nmsg
                  && mux_isspace(msg[i]))
            {
                i++;
            }

            if (  i < nmsg
               && msg[i] != '\"')
            {
                safe_copy_chr_ascii(' ', user, &p, LBUF_SIZE-1);
            }
        }
        while (  i < nmsg
              && msg[i] == '\"')
        {
             i++;
        }
    }
    else
    {
        while (  i < nmsg
              && !mux_isspace(msg[i]))
        {
            safe_copy_chr_ascii(msg[i], user, &p, LBUF_SIZE-1);
            i++;
        }
    }
    *p = '\0';
    while (  i < nmsg
          && mux_isspace(msg[i]))
    {
        i++;
    }
    p = pass;
    while (  i < nmsg
          && !mux_isspace(msg[i]))
    {
        safe_copy_chr_ascii(msg[i], pass, &p, LBUF_SIZE-1);
        i++;
    }
    *p = '\0';
}

void announce_disconnect(const dbref player, DESC *d, const UTF8 *reason)
{
    int num = count_player_descs(player);
    bool isSusp = g_access_list.isSuspect(&d->address);
    bool wasAutoDark = (d->flags & DS_AUTODARK) != 0;
    g_pIPlayerSession->AnnounceDisconnect(player, num,
        isSusp, wasAutoDark, reason, d->connlog_id);
    desc_delhash(d);
}

int boot_off(const dbref player, const UTF8 *message)
{
    int count = 0;
    const auto range = g_dbref_to_descriptors_map.equal_range(player);
    for (auto it = range.first; it != range.second; )
    {
        DESC* d = it->second;
        ++it;
        if (message && *message)
        {
            queue_string(d, message);
            queue_write_LEN(d, T("\r\n"), 2);
        }
        ganl_close_connection(d, R_BOOT);
        count++;
    }
    return count;
}

int boot_by_port(SOCKET port, bool bGod, const UTF8 *message)
{
    int count = 0;
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); )
    {
        DESC* d = *it;
        ++it;
        if (  d->socket == port
           && (  bGod
              || !(d->flags & DS_CONNECTED)
              || !God(d->player)))
        {
            if (  message
               && *message)
            {
                queue_string(d, message);
                queue_write_LEN(d, T("\r\n"), 2);
            }
            ganl_close_connection(d, R_BOOT);
            count++;
        }
    }
    return count;
}

/* ---------------------------------------------------------------------------
 * desc_reload: Reload parts of net descriptor that are based on db info.
 */

void desc_reload(dbref player)
{
    dbref aowner;
    int aflags;

    const auto range = g_dbref_to_descriptors_map.equal_range(player);
    for (auto it = range.first; it != range.second; ++it)
    {
        DESC* d = it->second;
        UTF8* buf = atr_pget(player, A_TIMEOUT, &aowner, &aflags);
        if (buf)
        {
            // Full-width parse then clamp into DESC::timeout (int) (#1402).
            //
            int64_t to = mux_atoi64(buf);
            if (to <= 0)
            {
                d->timeout = g_dc.idle_timeout;
            }
            else if (to > INT_MAX)
            {
                d->timeout = INT_MAX;
            }
            else
            {
                d->timeout = static_cast<int>(to);
            }
            free_lbuf(buf);
            buf = nullptr;
        }
    }
}

// ---------------------------------------------------------------------------
// fetch_session: Return number of sessions (or 0 if not logged in).
//

static DESC *find_least_idle(dbref target)
{
    CLinearTimeAbsolute ltaNewestLastTime;

    DESC *dLeastIdle = nullptr;
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        DESC* d = it->second;
        if (  nullptr == dLeastIdle
           || ltaNewestLastTime < d->last_time)
        {
            dLeastIdle = d;
            ltaNewestLastTime = d->last_time;
        }
    }
    return dLeastIdle;
}

int fetch_height(dbref target)
{
    DESC *d = find_least_idle(target);
    if (nullptr != d)
    {
        return d->height;
    }
    return 24;
}

int fetch_width(dbref target)
{
    DESC *d = find_least_idle(target);
    if (nullptr != d)
    {
        return d->width;
    }
    return 78;
}

// ---------------------------------------------------------------------------
// fetch_idle: Return smallest idle time for a player (or -1 if not logged in).
//
int64_t fetch_idle(dbref target)
{
    CLinearTimeAbsolute ltaNow;
    ltaNow.GetUTC();

    DESC *d = find_least_idle(target);
    if (nullptr != d)
    {
        CLinearTimeDelta ltdResult;
        ltdResult = ltaNow - d->last_time;
        return ltdResult.ReturnSeconds();
    }
    else
    {
        return -1;
    }
}

// ---------------------------------------------------------------------------
// find_oldest: Return the two earliest-connected descriptors for target
// (dOldest[0] oldest, dOldest[1] second-oldest or nullptr).
//
// Used by disconnect accounting to add only the non-overlapping interval when
// the oldest session ends while a newer one is still up (#1808).  Must update
// both minima: a later descriptor that is not a new absolute minimum can still
// be second-oldest.
//
void find_oldest(const dbref target, DESC *dOldest[2])
{
    dOldest[0] = nullptr;
    dOldest[1] = nullptr;

    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        DESC* d = it->second;
        if (  nullptr == dOldest[0]
           || d->connected_at < dOldest[0]->connected_at)
        {
            dOldest[1] = dOldest[0];
            dOldest[0] = d;
        }
        else if (  nullptr == dOldest[1]
                || d->connected_at < dOldest[1]->connected_at)
        {
            dOldest[1] = d;
        }
    }
}

// ---------------------------------------------------------------------------
// fetch_connect: Return largest connect time for a player (or -1 if not
// logged in).
//
int64_t fetch_connect(dbref target)
{
    DESC *dOldest[2];
    find_oldest(target, dOldest);
    if (dOldest[0])
    {
        CLinearTimeAbsolute ltaNow;
        CLinearTimeDelta ltdOldest;

        ltaNow.GetUTC();
        ltdOldest = ltaNow - dOldest[0]->connected_at;
        return ltdOldest.ReturnSeconds();
    }
    else
    {
        return -1;
    }
}

// ---------------------------------------------------------------------------
// find_desc_by_socket: Return connected descriptor matching a socket number,
// or nullptr if not found.  Used by softcode functions that accept a port
// number argument (height, width, doing, idle, etc.).
//
DESC *find_desc_by_socket(SOCKET s)
{
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if ((d->flags & DS_CONNECTED) && d->socket == s)
        {
            return d;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// find_desc_by_player: Return first connected descriptor for a player,
// or nullptr if not connected.
//
DESC *find_desc_by_player(dbref target)
{
    // The list has the newest connection first.  As in 2.12, that is the one.
    //
    for (DESC *d : g_descriptors_list)
    {
        if (  (d->flags & DS_CONNECTED)
           && d->player == target)
        {
            return d;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// get_total_connections: Return the total number of descriptor entries.
// Used by @list stats.
//
int get_total_connections(void)
{
    return static_cast<int>(g_dbref_to_descriptors_map.size());
}

// ---------------------------------------------------------------------------
// DESC field accessors: Let engine code query individual DESC fields without
// seeing the struct definition.  DESC* is opaque to engine files.
//
dbref desc_player(const DESC *d)
{
    return d->player;
}

int desc_height(const DESC *d)
{
    return d->height;
}

int desc_width(const DESC *d)
{
    return d->width;
}

int desc_encoding(const DESC *d)
{
    return d->encoding;
}

int desc_command_count(const DESC *d)
{
    return d->command_count;
}

const UTF8 *desc_ttype(const DESC *d)
{
    return d->ttype;
}

CLinearTimeAbsolute desc_last_time(const DESC *d)
{
    return d->last_time;
}

CLinearTimeAbsolute desc_connected_at(const DESC *d)
{
    return d->connected_at;
}

int desc_nvt_him_state(const DESC *d, unsigned char chOption)
{
    return d->nvt_him_state[chOption];
}

SocketState desc_socket_state(const DESC *d)
{
    return d->ss;
}

// ---------------------------------------------------------------------------
// for_each_connected_player: Call a function for each connected player dbref.
// Used by wall_broadcast, keepalive, and similar operations that need to
// iterate all connected sessions without touching DESC internals.
//
void for_each_connected_player(void (*callback)(dbref player, void *context), void *context)
{
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if (d->flags & DS_CONNECTED)
        {
            callback(d->player, context);
        }
    }
}

// ---------------------------------------------------------------------------
// set_player_encoding: Force a character encoding on all of a player's
// connections.  Called when the engine sets the UNICODE or ASCII flag.
//
void set_player_encoding(dbref target, int encoding)
{
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        DESC* d = it->second;
        if (encoding != d->encoding)
        {
            d->encoding = encoding;
            if (CHARSET_UTF8 == encoding)
            {
                d->raw_codepoint_state = CL_PRINT_START_STATE;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// reset_player_encoding: Reset all of a player's connections to their
// negotiated encoding.  Called when the engine clears the UNICODE or ASCII
// flag.
//
void reset_player_encoding(dbref target)
{
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        DESC* d = it->second;
        d->encoding = d->negotiated_encoding;
    }
}

// ---------------------------------------------------------------------------
// for_each_player_desc: Call a function for each descriptor belonging to a
// given player.  Used by fcache_send and similar per-player operations.
//
void for_each_player_desc(dbref target, void (*callback)(DESC *d, void *context), void *context)
{
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        callback(it->second, context);
    }
}

// ---------------------------------------------------------------------------
// send_keepalive_nops: Send a Telnet NOP to all connected players that have
// the KeepAlive flag set.  Creates traffic to keep NAT routers happy.
//
void send_keepalive_nops(void)
{
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if (  (d->flags & DS_CONNECTED)
           && (drv_Flags(d->player, FLAG_WORD2) & CKEEPALIVE))
        {
            const UTF8 aNOP[2] = { NVT_IAC, NVT_NOP };
            queue_write_LEN(d, aNOP, sizeof(aNOP));
        }
    }
}

// ---------------------------------------------------------------------------
// player_has_program: Return true if any descriptor for the given player has
// non-null program_data (i.e., the player is in @program mode).
//
bool player_has_program(dbref target)
{
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        if (nullptr != it->second->program_data)
        {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// detach_player_program: Remove program_data from all of a player's
// descriptors and return it.  The caller is responsible for freeing the
// returned program_data (and clearing its wait_regs).
//
program_data *detach_player_program(dbref target)
{
    program_data *program = nullptr;
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        DESC* d = it->second;
        if (it == range.first)
        {
            program = d->program_data;
        }
        else
        {
            mux_assert(program == d->program_data);
        }
        d->program_data = nullptr;
    }
    return program;
}

// ---------------------------------------------------------------------------
// set_player_program: Set program_data on all of a player's descriptors.
//
void set_player_program(dbref target, program_data *program)
{
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        it->second->program_data = program;
    }
}

// ---------------------------------------------------------------------------
// send_prog_prompt: Send the @program prompt ("> ") to all of a player's
// descriptors, using EOR or GA telnet sequences as appropriate.
//
void send_prog_prompt(dbref target)
{
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        DESC* d = it->second;
        queue_string(d, tprintf(T("%s>%s "), COLOR_INTENSE, COLOR_RESET));

        if (OPTION_YES == us_state(d, TELNET_EOR))
        {
            // Use telnet protocol's EOR command to show prompt.
            //
            const UTF8 aEOR[2] = { NVT_IAC, NVT_EOR };
            queue_write_LEN(d, aEOR, sizeof(aEOR));
        }
        else if (OPTION_YES != us_state(d, TELNET_SGA))
        {
            // Use telnet protocol's GOAHEAD command to show prompt.
            //
            const UTF8 aGoAhead[2] = { NVT_IAC, NVT_GA };
            queue_write_LEN(d, aGoAhead, sizeof(aGoAhead));
        }
    }
}

// ---------------------------------------------------------------------------
// send_text_to_player: Queue encoded text to all of a player's connections.
//
void send_text_to_player(dbref target, const UTF8 *text)
{
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        queue_string(it->second, text);
    }
}


// ---------------------------------------------------------------------------
// send_raw_to_player: Queue raw bytes to all of a player's connections.
//
void send_raw_to_player(dbref target, const UTF8 *data, size_t len)
{
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        queue_write_LEN(it->second, data, len);
    }
}

// ---------------------------------------------------------------------------
// count_player_descs: Return the number of descriptors for a given player.
//
int count_player_descs(dbref target)
{
    int count = 0;
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        count++;
    }
    return count;
}

// ---------------------------------------------------------------------------
// sum_player_command_count: Return the sum of command_count across all of a
// player's descriptors, or -1 if not connected.
//
int sum_player_command_count(dbref target)
{
    int sum = 0;
    bool bFound = false;
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        sum += it->second->command_count;
        bFound = true;
    }
    return bFound ? sum : -1;
}

// ---------------------------------------------------------------------------
// set_doing_all: Set the doing string on all of a player's descriptors.
//
void set_doing_all(dbref target, const UTF8 *doing, size_t len)
{
    if (len >= SIZEOF_DOING_STRING)
    {
        len = SIZEOF_DOING_STRING - 1;
    }
    const auto range = g_dbref_to_descriptors_map.equal_range(target);
    for (auto it = range.first; it != range.second; ++it)
    {
        memcpy(it->second->doing, doing, len + 1);
    }
}

// ---------------------------------------------------------------------------
// set_doing_least_idle: Set the doing string on the least-idle descriptor.
// Returns true if a descriptor was found.
//
bool set_doing_least_idle(dbref target, const UTF8 *doing, size_t len)
{
    if (len >= SIZEOF_DOING_STRING)
    {
        len = SIZEOF_DOING_STRING - 1;
    }
    DESC *d = find_least_idle(target);
    if (d)
    {
        memcpy(d->doing, doing, len + 1);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// update_all_desc_quotas: Add quota to all descriptors, clamped to max.
//
void update_all_desc_quotas(int nExtra, int nMax)
{
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        d->quota += nExtra;
        if (d->quota > nMax)
        {
            d->quota = nMax;
        }
    }
}

// ---------------------------------------------------------------------------
// broadcast_and_flush: Send text to all connected players matching flags,
// and flush output immediately.
//
void broadcast_and_flush(int inflags, const UTF8 *text)
{
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); )
    {
        DESC* d = *it;
        ++it;
        if (d->flags & DS_CONNECTED)
        {
            if ((drv_Flags(d->player, FLAG_WORD1) & inflags) == inflags)
            {
                queue_string(d, text);
                queue_write_LEN(d, T("\r\n"), 2);
                process_output(d, false);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// for_each_connected_desc: Call a function for each connected descriptor.
// Unlike for_each_connected_player (which only passes dbref), this passes
// the descriptor itself, along with player dbref and socket.
//
void for_each_connected_desc(void (*callback)(dbref player, SOCKET sock, void *context), void *context)
{
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if (d->flags & DS_CONNECTED)
        {
            callback(d->player, d->socket, context);
        }
    }
}

// A NOTE about AUTODARK: It only works for wizard players. Wizard players
// are automatically set DARK if they are not already set DARK and they have
// no session which is unidle.
//
// The AUTODARK state is cleared when at least one session becomes unidle.
// The AUTODARK state is also cleared when the last idle session is
// disconnected from the server (session shutdown or @shutdown).
//
void check_idle(void)
{
    CLinearTimeAbsolute ltaNow;
    ltaNow.GetUTC();

    // Land any pending "and N more" summary on the periodic sweep.  A run of
    // refusals otherwise only ends when a different address is refused or
    // someone logs in successfully -- and a sustained attacker produces
    // neither, so the count would sit unreported for the whole attack.  This
    // bounds refusal logging by TIME rather than by the attacker's rate,
    // which is the property we actually want.
    //
    refusal_log_flush();

    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); )
    {
        DESC* d = *it;
        ++it;
        if (d->flags & DS_AUTODARK)
        {
            continue;
        }
        if (d->flags & DS_CONNECTED)
        {
            if (g_dc.idle_timeout <= 0)
            {
                // Idle timeout checking on connected players is effectively disabled.
                // PennMUSH uses idle_timeout == 0. Rhost uses idel_timeout == -1.
                // We will be disabled for either setting.
                //
                continue;
            }

            CLinearTimeDelta ltdIdle = ltaNow - d->last_time;
            if (drv_Can_Idle(d->player))
            {
                if (  g_dc.idle_wiz_dark
                   && (drv_Flags(d->player, FLAG_WORD1) & (WIZARD|DARK)) == WIZARD
                   && ltdIdle.ReturnSeconds() > g_dc.idle_timeout)
                {
                    // Make sure this Wizard player does not have some other
                    // active session.
                    //
                    bool found = false;
                    auto range = g_dbref_to_descriptors_map.equal_range(d->player);
                    for (auto it = range.first; it != range.second; ++it)
                    {
                        DESC* d1 = it->second;
                        if (d1 != d)
                        {
                            CLinearTimeDelta ltd = ltaNow - d1->last_time;
                            if (ltd.ReturnSeconds() <= g_dc.idle_timeout)
                            {
                                 found = true;
                                 break;
                            }
                        }
                    }
                    if (!found)
                    {
                        drv_s_Flags(d->player, FLAG_WORD1, drv_Flags(d->player, FLAG_WORD1) | DARK);
                        auto range2 = g_dbref_to_descriptors_map.equal_range(d->player);
                        for (auto it = range2.first; it != range2.second; ++it)
                        {
                            DESC* d1 = it->second;
                            d1->flags |= DS_AUTODARK;
                        }
                    }
                }
            }
            else if (ltdIdle.ReturnSeconds() > d->timeout)
            {
                queue_write(d, T("*** Inactivity Timeout ***\r\n"));
                ganl_close_connection(d, R_TIMEOUT);
            }
        }
        else if (0 < g_dc.conn_timeout)
        {
            CLinearTimeDelta ltdIdle = ltaNow - d->connected_at;
            if (ltdIdle.ReturnSeconds() > g_dc.conn_timeout)
            {
                queue_write(d, T("*** Login Timeout ***\r\n"));
                ganl_close_connection(d, R_TIMEOUT);
            }
        }
    }
}


#define MAX_TRIMMED_NAME_LENGTH 31
LBUF_OFFSET trimmed_name(const dbref player, UTF8 cbuff[MBUF_SIZE], const LBUF_OFFSET nMin, const LBUF_OFFSET nMax, const LBUF_OFFSET nPad)
{
    mux_field nName = StripTabsAndTruncate(
                                             drv_Moniker(player),
                                             cbuff,
                                             MBUF_SIZE-1,
                                             nMax
                                           );
    nName = PadField( cbuff,
                      MBUF_SIZE-1,
                      nName.m_column <= nMin ? nMin + nPad : nName.m_column + nPad,
                      nName);
    return nName.m_column;
}

static UTF8 *trimmed_site(UTF8 *szName)
{
    thread_local UTF8 buff[MBUF_SIZE];

    size_t nLen = strlen(reinterpret_cast<char *>(szName));
    if (  g_dc.site_chars <= 0
       || nLen <= g_dc.site_chars)
    {
        return szName;
    }
    nLen = g_dc.site_chars;
    if (nLen > sizeof(buff)-1)
    {
        nLen = sizeof(buff)-1;
    }
    memcpy(buff, szName, nLen);
    buff[nLen] = '\0';
    return buff;
}

static void dump_users(DESC *e, const UTF8 *match, int key)
{
    DESC *d;
    UTF8 *fp, *sp, flist[4], slist[4];

    if (match)
    {
        while (mux_isspace(*match))
        {
            match++;
        }

        if (!*match)
        {
            match = nullptr;
        }
    }

    if (  (e->flags & (DS_PUEBLOCLIENT|DS_CONNECTED))
       && (drv_Flags(e->player, FLAG_WORD2) & HTML))
    {
        queue_write(e, T("<pre>"));
    }

    UTF8* buf = alloc_mbuf("dump_users");
    if (key == CMD_SESSION)
    {
        queue_write(e, T("                                    "));
        queue_write(e, T("     Characters Input----  Characters Output---\r\n"));
    }
    queue_write(e, T("Player Name             On For Idle "));
    if (key == CMD_SESSION)
    {
        queue_write(e, T("Port Pend  Lost     Total  Pend  Lost     Total\r\n"));
    }
    else if (  (e->flags & DS_CONNECTED)
            && drv_Wizard_Who(e->player)
            && key == CMD_WHO)
    {
        queue_write(e, T("  Room    Cmds   Host\r\n"));
    }
    else
    {
        if (  drv_Wizard_Who(e->player)
           || drv_See_Hidden(e->player))
        {
            queue_write(e, T("  "));
        }
        else
        {
            queue_write(e, T(" "));
        }
        {
            UTF8 doingBuf[SIZEOF_DOING_STRING];
            g_pIGameEngine->GetDoingHdr(doingBuf, sizeof(doingBuf));
            queue_string(e, doingBuf);
        }
        queue_write_LEN(e, T("\r\n"), 2);
    }
    int count = 0;

    CLinearTimeAbsolute ltaNow;
    ltaNow.GetUTC();

    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if (!(  (  (e->flags & DS_CONNECTED)
                && (drv_Flags(e->player, FLAG_WORD3) & SITEMON))
             || (d->flags & DS_CONNECTED)))
        {
            continue;
        }
        if (  !(d->flags & DS_CONNECTED)
           || !(drv_Flags(d->player, FLAG_WORD1) & DARK)
           || (  (e->flags & DS_CONNECTED)
              && (  drv_Wizard_Who(e->player)
                 || drv_See_Hidden(e->player))))
        {
            count++;
            if (  match
               && (  !(d->flags & DS_CONNECTED)
                  || string_prefix(drv_Name(d->player), match) == 0))
            {
                continue;
            }
            if (  key == CMD_SESSION
               && (  !(e->flags & DS_CONNECTED)
                  || !drv_Wizard_Who(e->player))
               && (  !(e->flags & DS_CONNECTED)
                  || !(d->flags & DS_CONNECTED)
                  || d->player != e->player))
            {
                continue;
            }

            // Get choice flags for wizards.
            //
            fp = flist;
            sp = slist;
            if (  (e->flags & DS_CONNECTED)
               && drv_Wizard_Who(e->player))
            {
                if (  (d->flags & DS_CONNECTED)
                   && (drv_Flags(d->player, FLAG_WORD1) & DARK))
                {
                    if (d->flags & DS_AUTODARK)
                    {
                        safe_copy_chr_ascii('d', flist, &fp, sizeof(flist)-1);
                    }
                    else
                    {
                        safe_copy_chr_ascii('D', flist, &fp, sizeof(flist)-1);
                    }
                }
                if (d->flags & DS_CONNECTED)
                {
                    if (drv_Flags(d->player, FLAG_WORD2) & UNFINDABLE)
                    {
                        safe_copy_chr_ascii('U', flist, &fp, sizeof(flist)-1);
                    }
                    else
                    {
                        const dbref room_it = drv_WhereRoom(d->player);
                        if (drv_Good_obj(room_it))
                        {
                            if (drv_Flags(room_it, FLAG_WORD2) & UNFINDABLE)
                            {
                                safe_copy_chr_ascii('u', flist, &fp, sizeof(flist)-1);
                            }
                        }
                        else
                        {
                            safe_copy_chr_ascii('u', flist, &fp, sizeof(flist)-1);
                        }
                    }

                    if (drv_Flags(drv_Owner(d->player), FLAG_WORD2) & SUSPECT)
                    {
                        safe_copy_chr_ascii('+', flist, &fp, sizeof(flist)-1);
                    }
                }
                const int host_info = g_access_list.check(&d->address);
                if (host_info & HI_FORBID)
                {
                    safe_copy_chr_ascii('F', slist, &sp, sizeof(slist)-1);
                }
                if (host_info & HI_REGISTER)
                {
                    safe_copy_chr_ascii('R', slist, &sp, sizeof(slist)-1);
                }
                if (host_info & HI_SUSPECT)
                {
                    safe_copy_chr_ascii('+', slist, &sp, sizeof(slist)-1);
                }
                if (host_info & HI_NOGUEST)
                {
                    safe_copy_chr_ascii('G', slist, &sp, sizeof(slist)-1);
                }
            }
            else if (  (e->flags & DS_CONNECTED)
                    && (d->flags & DS_CONNECTED)
                    && drv_See_Hidden(e->player)
                    && (drv_Flags(d->player, FLAG_WORD1) & DARK))
            {
                if (d->flags & DS_AUTODARK)
                {
                    safe_copy_chr_ascii('d', flist, &fp, sizeof(flist)-1);
                }
                else
                {
                    safe_copy_chr_ascii('D', flist, &fp, sizeof(flist)-1);
                }
            }
            *fp = '\0';
            *sp = '\0';

            CLinearTimeDelta ltdConnected = ltaNow - d->connected_at;
            CLinearTimeDelta ltdLastTime  = ltaNow - d->last_time;

            thread_local UTF8 NameField[MBUF_SIZE];
            mux_strncpy(NameField, T("<Unconnected>"), sizeof(NameField)-1);
            size_t vwNameField = strlen(reinterpret_cast<char*>(NameField));
            if (d->flags & DS_CONNECTED)
            {
                vwNameField = trimmed_name(d->player, NameField, 18, MAX_TRIMMED_NAME_LENGTH, 1);
            }

            // The width size allocated to the 'On For' field.
            //
            const size_t nOnFor = 30 - vwNameField;

            const UTF8 *pTimeStamp1 = drv_TimeFormat1(ltdConnected.ReturnSeconds(), nOnFor);
            const UTF8 *pTimeStamp2 = drv_TimeFormat2(ltdLastTime.ReturnSeconds());

            if (  (e->flags & DS_CONNECTED)
               && drv_Wizard_Who(e->player)
               && key == CMD_WHO)
            {
                mux_sprintf(buf, MBUF_SIZE, T("%s%s %4s%-3s#%-6d%5d%3s%s\r\n"),
                    NameField,
                    pTimeStamp1,
                    pTimeStamp2,
                    flist,
                    ((d->flags & DS_CONNECTED) ? drv_Location(d->player) : -1),
                    d->command_count,
                    slist,
                    trimmed_site(((d->username[0] != '\0') ? tprintf(T("%s@%s"), d->username, d->addr) : d->addr)));
            }
            else if (key == CMD_SESSION)
            {
                // size_t counters need %zu; SOCKET is pointer-width on Win64
                // so cast to unsigned long long with %llu (#1809).
                //
                mux_sprintf(buf, MBUF_SIZE,
                    T("%s%s %4s%5llu%5zu%6zu%10zu%6zu%6zu%10zu\r\n"),
                    NameField,
                    pTimeStamp1,
                    pTimeStamp2,
                    static_cast<unsigned long long>(d->socket),
                    d->input_size, d->input_lost,
                    d->input_tot,
                    d->output_size, d->output_lost,
                    d->output_tot);
            }
            else if (  drv_Wizard_Who(e->player)
                    || drv_See_Hidden(e->player))
            {
                mux_sprintf(buf, MBUF_SIZE, T("%s%s %4s%-3s%s\r\n"),
                    NameField,
                    pTimeStamp1,
                    pTimeStamp2,
                    flist,
                    d->doing);
            }
            else
            {
                mux_sprintf(buf, MBUF_SIZE, T("%s%s %4s  %s\r\n"),
                    NameField,
                    pTimeStamp1,
                    pTimeStamp2,
                    d->doing);
            }
            queue_string(e, buf);
        }
    }

    // Sometimes I like the ternary operator.
    //
    int nRecPlayers = 0;
    g_pIGameEngine->GetRecordPlayers(&nRecPlayers);
    mux_sprintf(buf, MBUF_SIZE, T("%d Player%slogged in, %d record, %s maximum.\r\n"), count,
        (count == 1) ? T(" ") : T("s "), nRecPlayers,
        (g_dc.max_players == -1) ? T("no") : mux_ltoa_t(g_dc.max_players));
    queue_write(e, buf);

    if (  (e->flags & (DS_PUEBLOCLIENT|DS_CONNECTED))
       && (drv_Flags(e->player, FLAG_WORD2) & HTML))
    {
        queue_write(e, T("</pre>"));
    }
    free_mbuf(buf);
}

static const UTF8 *DumpInfoTable[] =
{
#if defined(REALITY_LVLS)
    T("REALITY_LVLS"),
#endif
#if defined(STUB_SLAVE)
    T("STUB_SLAVE"),
#endif
#if defined(WOD_REALMS)
    T("WOD_REALMS"),
#endif
    nullptr
};

static void dump_info(DESC *arg_desc)
{
    size_t nDumpInfoTable = 0;
    while (  nDumpInfoTable < sizeof(DumpInfoTable)/sizeof(DumpInfoTable[0])
          && nullptr != DumpInfoTable[nDumpInfoTable])
    {
        nDumpInfoTable++;
    }

    const UTF8 **LocalDumpInfoTable = drv_GetInfoTable();
    size_t nLocalDumpInfoTable = 0;
    while (nullptr != LocalDumpInfoTable[nLocalDumpInfoTable])
    {
        nLocalDumpInfoTable++;
    }

    if (  0 == nDumpInfoTable
       && 0 == nLocalDumpInfoTable)
    {
        queue_write(arg_desc, T("### Begin INFO 1\r\n"));
    }
    else
    {
        queue_write(arg_desc, T("### Begin INFO 1.1\r\n"));
    }

    queue_string(arg_desc, tprintf(T("Name: %s\r\n"), g_dc.mud_name));

    CLinearTimeAbsolute lta;
    g_pIGameEngine->GetStartTime(&lta);
    lta.UTC2Local();
    const UTF8 *temp = lta.ReturnDateString();
    queue_write(arg_desc, tprintf(T("Uptime: %s\r\n"), temp));

    int count = 0;
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC* d = *it;
        if (d->flags & DS_CONNECTED)
        {
            if (!drv_Good_obj(d->player))
            {
                continue;
            }
            if (  !(drv_Flags(d->player, FLAG_WORD1) & DARK)
               || (  (arg_desc->flags & DS_CONNECTED)
                  && drv_See_Hidden(arg_desc->player)))
            {
                count++;
            }
        }
    }
    queue_write(arg_desc, tprintf(T("Connected: %d\r\n"), count));
    queue_write(arg_desc, tprintf(T("Size: %d\r\n"), drv_GetDbTop()));
    queue_write(arg_desc, tprintf(T("Version: %s\r\n"), g_short_ver));

    if (  0 != nDumpInfoTable
       || 0 != nLocalDumpInfoTable)
    {
        UTF8 *buf = alloc_lbuf("dump_info");
        UTF8 *bp  = buf;

        size_t i;
        bool bFirst = true;
        safe_str(T("Patches: "), buf, &bp);
        for (i = 0; i < nDumpInfoTable; i++)
        {
            if (!bFirst)
            {
                safe_chr(' ', buf, &bp);
            }
            else
            {
                bFirst = false;
            }
            safe_str(DumpInfoTable[i], buf, &bp);
        }

        for (i = 0; i < nLocalDumpInfoTable; i++)
        {
            if (!bFirst)
            {
                safe_chr(' ', buf, &bp);
            }
            else
            {
                bFirst = false;
            }
            safe_str(LocalDumpInfoTable[i], buf, &bp);
        }
        *bp = '\0';
        queue_write(arg_desc, buf);
        free_lbuf(buf);
        queue_write(arg_desc, T("\r\n"));
    }
    queue_write(arg_desc, T("### End INFO\r\n"));
}



NAMETAB logout_cmdtable[] =
{
    {T("DOING"),         5,  CA_PUBLIC,  CMD_DOING},
    {T("LOGOUT"),        6,  CA_PUBLIC,  CMD_LOGOUT},
    {T("OUTPUTPREFIX"), 12,  CA_PUBLIC,  CMD_PREFIX|CMD_NOxFIX},
    {T("OUTPUTSUFFIX"), 12,  CA_PUBLIC,  CMD_SUFFIX|CMD_NOxFIX},
    {T("QUIT"),          4,  CA_PUBLIC,  CMD_QUIT},
    {T("SESSION"),       7,  CA_PUBLIC,  CMD_SESSION},
    {T("WHO"),           3,  CA_PUBLIC,  CMD_WHO},
    {T("PUEBLOCLIENT"), 12,  CA_PUBLIC,  CMD_PUEBLOCLIENT},
    {T("HELP"),          4,  CA_PUBLIC,  CMD_HELP},
    {T("INFO"),          4,  CA_PUBLIC,  CMD_INFO},
    {nullptr,            0,          0,         0}
};

void init_logout_cmdtab(void)
{
    NAMETAB *cp;

    // Make the htab bigger than the number of entries so that we find things
    // on the first check.  Remember that the admin can add aliases.
    //
    for (cp = logout_cmdtable; cp->flag; cp++)
    {
        g_logout_cmd_htab.emplace(std::vector<UTF8>(cp->name, cp->name + strlen(reinterpret_cast<const char *>(cp->name))), cp);
    }
}

// ---------------------------------------------------------------------------
// Connection-refusal log damping  (`nospam_connect`, named and behaved after
// RhostMUSH's parameter of the same name).
//
// Every defense in this file answers an abusive connection by refusing it and
// writing a log line.  That makes the log itself the next resource to attack:
// a flood we successfully refuse still fills a disk.  Rhost's help text names
// the threat outright -- "Real twinkish players may try multiple connects to
// overload a log file".
//
//   0  log every refusal
//   1  log the first of a consecutive run from one address, then a single
//      summary line when the run ends (default -- loses no signal)
//   2  do not log refusals at all
//
// Like Rhost's, this is one address slot plus a counter: the state cannot
// grow, so the anti-flood measure is not itself floodable.  Wizard monitor
// output is unaffected either way.
//
static UTF8 g_nospam_lastsite[MBUF_SIZE] = { '\0' };
static int  g_nospam_counter = 0;

// Emit the pending "and N more" summary, if any.  Called when the run ends --
// either a different address is refused, or a connection is accepted.
//
static void refusal_log_summary(void)
{
    if (  g_nospam_counter <= 0
       || '\0' == g_nospam_lastsite[0])
    {
        g_nospam_counter = 0;
        return;
    }

    STARTLOG(LOG_NET | LOG_SECURITY, "NET", "SPAM");
    UTF8 *buf = alloc_mbuf("refusal_log.summary");
    mux_sprintf(buf, MBUF_SIZE,
        T("[%s] Connection refused [total %d more time%s]."),
        g_nospam_lastsite, g_nospam_counter,
        (1 == g_nospam_counter) ? T("") : T("s"));
    g_pILog->log_text(buf);
    free_mbuf(buf);
    ENDLOG;

    g_nospam_counter = 0;
}

// True if this refusal should be logged in full right now.
//
bool refusal_log_wanted(const UTF8 *pAddr)
{
    if (g_dc.nospam_connect <= 0)
    {
        return true;
    }
    if (2 <= g_dc.nospam_connect)
    {
        return false;
    }

    if (  nullptr != pAddr
       && 0 == strcmp(reinterpret_cast<const char *>(pAddr),
                      reinterpret_cast<const char *>(g_nospam_lastsite)))
    {
        // Same address as the run in progress: count it, stay quiet.
        //
        g_nospam_counter++;
        return false;
    }

    // A different address ends the previous run.
    //
    refusal_log_summary();
    if (nullptr != pAddr)
    {
        mux_strncpy(g_nospam_lastsite, pAddr, sizeof(g_nospam_lastsite) - 1);
    }
    else
    {
        g_nospam_lastsite[0] = '\0';
    }
    return true;
}

// A successful login ends any run of refusals.
//
// Rhost flushes on an accepted connection because its refusals happen at
// accept.  Ours also refuse at login, and every login attempt arrives on a
// freshly accepted socket -- so flushing on accept would end the run before
// every single refusal and defeat the damping entirely.
//
void refusal_log_flush(void)
{
    if (g_dc.nospam_connect <= 0)
    {
        return;
    }
    refusal_log_summary();
    g_nospam_lastsite[0] = '\0';
}

// ---------------------------------------------------------------------------
// Per-source token buckets.
//
// Two front-door defenses need the same shape: remember, per source address,
// how much of some budget has been spent recently, and refuse once it runs
// out.  One mechanism, two instances (see g_login_fail and g_connect_rate
// below).
//
// The table must not become the resource it protects: a fixed array, scanned
// linearly, no allocation and no growth -- there is nothing here to flood.
// When it is full, eviction takes the LEAST suspicious entry (the fullest
// bucket, oldest as tie-break), so table pressure never costs us the record
// of an active attacker; fully-refilled buckets carry no information and go
// first.
//
// Keying is by mux_sockaddr::source_key(): the v4 address, or the v6 /64
// PREFIX.  One IPv6 customer normally holds a whole /64, so keying on the
// full address would let one attacker both evade the budget entirely and
// flood the table with single-use entries.
//
#define SOURCE_BUCKET_SLOTS 512

typedef struct
{
    size_t  nKey;        // 0 => slot free
    UTF8    aKey[8];     // v4 address, or v6 /64 prefix
    double  tokens;      // budget remaining
    int64_t tLast;       // when `tokens` was last brought current (seconds)
} source_bucket;

// Budget regained per second: a full refill of nLimit over nPeriod seconds.
//
static double bucket_rate(int nLimit, int nPeriod)
{
    if (nPeriod <= 0)
    {
        nPeriod = 1;
    }
    return static_cast<double>(nLimit) / nPeriod;
}

// Find this source's bucket, bringing its token count current.  With bCreate,
// allocate one if absent, evicting as described above when the table is full.
//
static source_bucket *bucket_find(source_bucket *aTable, const UTF8 *pKey,
    size_t nKey, int nLimit, int nPeriod, int64_t tNow, bool bCreate)
{
    source_bucket *pFree = nullptr;
    source_bucket *pEvict = nullptr;
    for (int i = 0; i < SOURCE_BUCKET_SLOTS; i++)
    {
        source_bucket *p = &aTable[i];
        if (0 == p->nKey)
        {
            if (nullptr == pFree)
            {
                pFree = p;
            }
            continue;
        }

        if (  p->nKey == nKey
           && 0 == memcmp(p->aKey, pKey, nKey))
        {
            double t = p->tokens + (tNow - p->tLast) * bucket_rate(nLimit, nPeriod);
            if (t >= nLimit)
            {
                t = nLimit;
            }
            p->tokens = t;
            p->tLast = tNow;
            return p;
        }

        if (  nullptr == pEvict
           || p->tokens > pEvict->tokens
           || (  p->tokens == pEvict->tokens
              && p->tLast < pEvict->tLast))
        {
            pEvict = p;
        }
    }

    if (!bCreate)
    {
        return nullptr;
    }

    source_bucket *p = (nullptr != pFree) ? pFree : pEvict;
    if (nullptr == p)
    {
        return nullptr;
    }
    p->nKey = nKey;
    memcpy(p->aKey, pKey, nKey);
    p->tokens = nLimit;
    p->tLast = tNow;
    return p;
}

// True if this source has spent its budget.  *pWait gets the whole seconds
// until one unit is affordable again.  A source with no bucket has spent
// nothing and is always allowed.
//
static bool bucket_over_budget(source_bucket *aTable, int nLimit, int nPeriod,
                               const MUX_SOCKADDR &sa, int *pWait)
{
    if (nLimit <= 0)
    {
        return false;
    }

    UTF8 aKey[8];
    size_t nKey = sa.source_key(aKey, sizeof(aKey));
    if (0 == nKey)
    {
        return false;
    }

    CLinearTimeAbsolute ltaNow;
    ltaNow.GetUTC();
    source_bucket *p = bucket_find(aTable, aKey, nKey, nLimit, nPeriod,
        static_cast<int64_t>(ltaNow.ReturnSeconds()), false);
    if (  nullptr == p
       || 1.0 <= p->tokens)
    {
        return false;
    }

    double rate = bucket_rate(nLimit, nPeriod);
    int nWait = (0.0 < rate) ? static_cast<int>((1.0 - p->tokens) / rate) + 1 : 1;
    if (nullptr != pWait)
    {
        *pWait = nWait;
    }
    return true;
}

// Charge one unit against this source.
//
static void bucket_charge(source_bucket *aTable, int nLimit, int nPeriod,
                          const MUX_SOCKADDR &sa)
{
    if (nLimit <= 0)
    {
        return;
    }

    UTF8 aKey[8];
    size_t nKey = sa.source_key(aKey, sizeof(aKey));
    if (0 == nKey)
    {
        return;
    }

    CLinearTimeAbsolute ltaNow;
    ltaNow.GetUTC();
    source_bucket *p = bucket_find(aTable, aKey, nKey, nLimit, nPeriod,
        static_cast<int64_t>(ltaNow.ReturnSeconds()), true);
    if (nullptr == p)
    {
        return;
    }

    p->tokens -= 1.0;
    if (p->tokens < 0.0)
    {
        p->tokens = 0.0;
    }
}

// ---------------------------------------------------------------------------
// Instance 1: per-source failed-login throttle.
//
// `retry_limit` (default 3) is per-SOCKET: after three bad passwords the
// connection closes, and the attacker simply reconnects for three more.  There
// is no memory across connections, so brute-force-by-reconnect is unbounded.
// This bucket is that memory.
//
// Two shapes of this defense are actively HARMFUL in a MUSH and are not used
// here:
//
//   * A per-ACCOUNT lockout.  Player names are public (WHO, in-game, the
//     directory), so anyone could lock any player -- including a wizard --
//     out of their own game by spamming failures at their name.  That trades
//     a brute-force risk for a guaranteed griefing tool.
//
//   * A delay before answering a failed login.  This server is
//     single-threaded; sleeping to slow one attacker stops the world for
//     every other player.  The throttle must be non-blocking, so it refuses
//     rather than stalls.
//
// The dorm/NAT tradeoff is real and deliberate: many unrelated players share
// one address, so an exhausted bucket does briefly refuse legitimate players
// from that address.  It is bounded (the bucket refills continuously, so the
// wait is seconds, not a lockout), the default budget is generous relative to
// how often real players mistype, and an admin can widen or disable it.  Note
// there is deliberately no "this source already has an authenticated session"
// exemption: it would read as dorm-friendly but hand a full bypass to exactly
// the attacker who worries us most -- an existing player going after someone
// else's account.
//
static source_bucket g_login_fail[SOURCE_BUCKET_SLOTS];

static bool login_fail_over_budget(const MUX_SOCKADDR &sa, int *pWait)
{
    return bucket_over_budget(g_login_fail, g_dc.login_fail_limit,
                              g_dc.login_fail_period, sa, pWait);
}

static void login_fail_record(const MUX_SOCKADDR &sa)
{
    bucket_charge(g_login_fail, g_dc.login_fail_limit,
                  g_dc.login_fail_period, sa);
}

// ---------------------------------------------------------------------------
// Instance 2: per-source connection-rate limit (connect/disconnect churn).
//
// The other two front-door caps both miss this.  max_preauth_sitecons bounds
// how many pre-auth connections are held at ONCE, and login_fail_limit bounds
// FAILED LOGINS -- so an attacker who connects and immediately disconnects,
// never logging in and never failing a login, is touched by neither.  Each
// cycle still costs an accept, a DESC, the welcome screen's file dump, the
// site checks, and a log line.  This bounds that.
//
// Modelled on RhostMUSH's max_lastsite_cnt / min_con_attempt, and their names
// are kept.  Two deliberate differences:
//
//   * The RESPONSE is a transient refusal, not their lastsite_paranoia
//     auto-register/auto-forbid.  A permanent sitelock earned by a burst is
//     precisely the wrong answer on a shared address: one abuser in a dorm
//     would lock out the building until an admin noticed and undid it by
//     hand.  A refusal that heals as the bucket refills costs a legitimate
//     player seconds.  Admins who want the permanent form already have
//     forbid_site, now with graduated thresholds.
//
//   * The COUNTING is a true per-source bucket.  Rhost keeps one "last site"
//     slot, so only CONSECUTIVE connections from one address count and a
//     single interleaved connection from anywhere else resets the counter --
//     trivially walked around by alternating two addresses.  Being keyed
//     per-source, ours cannot be reset that way; it is correspondingly
//     stricter, which is why the default budget is more generous than theirs.
//
static source_bucket g_connect_rate[SOURCE_BUCKET_SLOTS];

bool connect_rate_exceeded(const MUX_SOCKADDR &sa, int *pWait)
{
    return bucket_over_budget(g_connect_rate, g_dc.max_lastsite_cnt,
                              g_dc.min_con_attempt, sa, pWait);
}

void connect_rate_charge(const MUX_SOCKADDR &sa)
{
    bucket_charge(g_connect_rate, g_dc.max_lastsite_cnt,
                  g_dc.min_con_attempt, sa);
}

static void failconn(const UTF8 *logcode, const UTF8 *logtype, const UTF8 *logreason,
                     DESC *d, int disconnect_reason,
                     dbref player, int filecache, UTF8 *motd_msg, UTF8 *command,
                     UTF8 *user, UTF8 *password, const UTF8 *cmdsave)
{
    STARTLOG(LOG_LOGIN | LOG_SECURITY, logcode, "RJCT");
    UTF8 *buff = alloc_mbuf("failconn.LOG");
    mux_sprintf(buff, MBUF_SIZE, T("[%llu/%s] %s rejected to "), static_cast<unsigned long long>(d->socket), d->addr, logtype);
    g_pILog->log_text(buff);
    free_mbuf(buff);
    if (player != NOTHING)
    {
        g_pILog->log_name(player);
    }
    else
    {
        g_pILog->log_text(user);
    }
    g_pILog->log_text(T(" ("));
    g_pILog->log_text(logreason);
    g_pILog->log_text(T(")"));
    ENDLOG;
    fcache_dump(d, filecache);
    if (*motd_msg)
    {
        queue_string(d, motd_msg);
        queue_write_LEN(d, T("\r\n"), 2);
    }
    free_lbuf(command);
    free_lbuf(user);
    free_lbuf(password);
    ganl_close_connection(d, disconnect_reason);
    g_debug_cmd = cmdsave;
    return;
}

void site_mon_send(SOCKET, const UTF8 *, DESC *, const UTF8 *);

const UTF8 *connect_fail = T("Either that player does not exist, or has a different password.\r\n");

static bool check_connect(DESC *d, UTF8 *msg)
{
    UTF8 *buff;
    dbref player, aowner;
    int aflags, nplayers;

    const UTF8 *cmdsave = g_debug_cmd;
    g_debug_cmd = T("< check_connect >");

    // Hide the password length from SESSION.  Saturating: WebSocket input
    // historically never charged input_tot before this subtract, so a
    // bare `-=` underflowed size_t to ~SIZE_MAX (#1807).
    //
    {
        const size_t nHide = strlen(reinterpret_cast<char*>(msg)) + 1;
        if (d->input_tot >= nHide)
        {
            d->input_tot -= nHide;
        }
        else
        {
            d->input_tot = 0;
        }
    }

    // Crack the command apart.
    //
    UTF8 *command = alloc_lbuf("check_conn.cmd");
    UTF8 *user = alloc_lbuf("check_conn.user");
    UTF8 *password = alloc_lbuf("check_conn.pass");
    parse_connect(msg, command, user, password);

    int host_info = g_access_list.check(&d->address);

    // At this point, command, user, and password are all less than
    // MBUF_SIZE.
    //
    if (  strncmp(reinterpret_cast<char*>(command), "co", 2) == 0
       || strncmp(reinterpret_cast<char*>(command), "cd", 2) == 0)
    {
        bool isGuest = false;
        if (string_prefix(user, g_dc.guest_prefix))
        {
            if (host_info & HI_NOGUEST)
            {
                // Someone from an IP with guest restrictions is
                // trying to use a guest account. Give them the blurb
                // most likely to have instructions about requesting a
                // character by other means and then fail this
                // connection.
                //
                // The guest 'power' is handled separately further
                // down.
                //
                failconn(T("CONN"), T("Connect"), T("Guest Site Forbidden"), d,
                    R_GAMEDOWN, NOTHING, FC_CONN_REG, g_dc.downmotd_msg,
                    command, user, password, cmdsave);
                return false;
            }

            if (g_dc.control_flags & CF_LOGIN)
            {
                if (  g_dc.number_guests <= 0
                   || !drv_Good_obj(g_dc.guest_char)
                   || !(g_dc.control_flags & CF_GUEST))
                {
                    queue_write(d, T("Guest logins are disabled.\r\n"));
                    free_lbuf(command);
                    free_lbuf(user);
                    free_lbuf(password);
                    g_debug_cmd = cmdsave;
                    return false;
                }

                const UTF8* p = drv_CreateGuest(d);
                if (!p)
                {
                    free_lbuf(command);
                    free_lbuf(user);
                    free_lbuf(password);
                    g_debug_cmd = cmdsave;
                    return false;
                }
                mux_strncpy(user, p, LBUF_SIZE-1);
                mux_strncpy(password, reinterpret_cast<const UTF8*>(GUEST_PASSWORD), LBUF_SIZE-1);
                isGuest = true;
            }
        }

        // See if this connection would exceed the max #players.
        //
        if (g_dc.max_players < 0)
        {
            nplayers = g_dc.max_players - 1;
        }
        else
        {
            nplayers = 0;
            for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
            {
                DESC* d2 = *it;
                if (d2->flags & DS_CONNECTED)
                {
                    nplayers++;
                }
            }
        }

        // Has this source spent its failure budget?  Checked BEFORE the
        // password test, so a source under throttle also stops costing us the
        // password hash on every guess.  Guests are exempt: they authenticate
        // with a fixed password and are separately bounded by the guest pool,
        // so a full pool would otherwise charge failures against the site.
        //
        int nWait = 0;
        if (  !isGuest
           && login_fail_over_budget(d->address, &nWait))
        {
            UTF8 *tbuf = alloc_mbuf("check_conn.throttle");
            mux_sprintf(tbuf, MBUF_SIZE,
                T("Too many failed login attempts from your address.  Please wait %d second%s and try again.\r\n"),
                nWait, (1 == nWait) ? T("") : T("s"));
            queue_write(d, tbuf);
            free_mbuf(tbuf);

            // One damping decision drives both the log line and the staff
            // broadcast; refusal_log_wanted() advances the run counter, so it
            // must be called exactly once per refusal.
            //
            const bool bTell = refusal_log_wanted(d->addr);
            if (bTell)
            {
                STARTLOG(LOG_LOGIN | LOG_SECURITY, "CON", "THR");
                buff = alloc_lbuf("check_conn.LOG.throttle");
                mux_sprintf(buff, LBUF_SIZE,
                    T("[%llu/%s] Throttled connect to ‘%s’: failure budget spent, %ds remaining."),
                    static_cast<unsigned long long>(d->socket), d->addr, user, nWait);
                g_pILog->log_text(buff);
                free_lbuf(buff);
                ENDLOG;

                // Tell the humans too, naming the action taken.  The DESC is
                // still live here (we keep the socket), so pass it.
                //
                {
                    UTF8 siteBuf[MBUF_SIZE];
                    d->address.ntop(siteBuf, sizeof(siteBuf));
                    site_mon_send(d->socket, siteBuf, d,
                        T("Login throttled [failed-login budget spent]"));
                }
            }

            // The socket is deliberately left open and retries_left is left
            // alone: the attempt never reached a password check, so it is not
            // a failed login.  conn_timeout still reaps the connection if it
            // just sits here.
            //
            free_lbuf(command);
            free_lbuf(user);
            free_lbuf(password);
            g_debug_cmd = cmdsave;
            return true;
        }

        UTF8 host_address[MBUF_SIZE];
        d->address.ntop(host_address, sizeof(host_address));
        g_pIPlayerSession->ConnectPlayer(user, password,
            d->addr, d->username, host_address, &player);
        if (  player == NOTHING
           || (!isGuest && drv_CheckGuest(player)))
        {
            // Not a player, or wrong password.
            //
            if (!isGuest)
            {
                login_fail_record(d->address);
            }
            queue_write(d, connect_fail);
            STARTLOG(LOG_LOGIN | LOG_SECURITY, "CON", "BAD");
            buff = alloc_lbuf("check_conn.LOG.bad");
            mux_sprintf(buff, LBUF_SIZE, T("[%llu/%s] Failed connect to ‘%s’"), static_cast<unsigned long long>(d->socket), d->addr, user);
            g_pILog->log_text(buff);
            free_lbuf(buff);
            ENDLOG;
            if (--(d->retries_left) <= 0)
            {
                free_lbuf(command);
                free_lbuf(user);
                free_lbuf(password);
                ganl_close_connection(d, R_BADLOGIN);
                g_debug_cmd = cmdsave;
                return false;
            }
        }
        else if (  (  (g_dc.control_flags & CF_LOGIN)
                   && (nplayers < g_dc.max_players))
                || drv_WizRoy(player)
                || God(player))
        {
            if (  strncmp(reinterpret_cast<char*>(command), "cd", 2) == 0
               && (  drv_Wizard(player)
                  || God(player)))
            {
                drv_s_Flags(player, FLAG_WORD1, drv_Flags(player, FLAG_WORD1) | DARK);
            }

            // Make sure we don't have a guest from an unwanted host.
            // The majority of these are handled above.
            //
            // The following code handles the case where a staffer
            // (#1-only by default) has specifically given the guest 'power'
            // to an existing player.
            //
            // In this case, the player -already- has an account complete
            // with password. We still fail the connection to -this- player
            // but if the site isn't register_sited, this player can simply
            // auto-create another player. So, the procedure is not much
            // different from @newpassword'ing them. Oh well. We are just
            // following orders. ;)
            //
            if (  (drv_Powers(player) & POW_GUEST)
               && (host_info & HI_NOGUEST))
            {
                failconn(T("CON"), T("Connect"), T("Guest Site Forbidden"), d,
                    R_GAMEDOWN, player, FC_CONN_SITE,
                    g_dc.downmotd_msg, command, user, password,
                    cmdsave);
                return false;
            }

            // Logins are enabled, or wiz or god.
            //
            STARTLOG(LOG_LOGIN, "CON", "LOGIN");
            buff = alloc_mbuf("check_conn.LOG.login");
            mux_sprintf(buff, MBUF_SIZE, T("[%llu/%s] Connected to "), static_cast<unsigned long long>(d->socket), d->addr);
            g_pILog->log_text(buff);
            g_pILog->log_name_and_loc(player);
            free_mbuf(buff);
            ENDLOG;
            d->flags |= DS_CONNECTED;
            d->connected_at.GetUTC();
            d->player = player;

            // Check to see if the player is currently running an
            // @program. If so, drop the new descriptor into it.
            //
            const auto range = g_dbref_to_descriptors_map.equal_range(player);
            for (auto it = range.first; it != range.second; ++it)
            {
                DESC* d2 = it->second;
                if (  nullptr != d2->program_data
                   && nullptr == d->program_data)
                {
                    d->program_data = d2->program_data;
                }
                else if (nullptr != d2->program_data)
                {
                    // Enforce that all program_data pointers for this player
                    // are the same.
                    //
                    mux_assert(d->program_data == d2->program_data);
                }
            }

            // Give the player the MOTD file and the settable MOTD
            // message(s). Use raw notifies so the player doesn't try
            // to match on the text.
            //
            if (drv_Powers(player) & POW_GUEST)
            {
                fcache_dump(d, FC_CONN_GUEST);
            }
            else
            {
                buff = atr_get("check_connect.2375", player, A_LAST, &aowner, &aflags);
                if (*buff == '\0')
                    fcache_dump(d, FC_CREA_NEW);
                else
                    fcache_dump(d, FC_MOTD);
                if (drv_Wizard(player))
                    fcache_dump(d, FC_WIZMOTD);
                free_lbuf(buff);
            }
            {
                desc_addhash(d);
                int num_con = count_player_descs(player);
                bool isPueblo = (d->flags & DS_PUEBLOCLIENT) != 0;
                bool isSusp = g_access_list.isSuspect(&d->address);
                int timeout = g_dc.idle_timeout;
                refusal_log_flush();
                g_pIPlayerSession->AnnounceConnect(player, num_con,
                    isPueblo, isSusp, d->addr, d->username, host_address,
                    &timeout, &d->connlog_id);
                d->timeout = timeout;
            }

            // If stuck in an @prog, show the prompt.
            //
            if (nullptr != d->program_data)
            {
                queue_write_LEN(d, T(">\377\371"), 3);
            }

        }
        else if (!(g_dc.control_flags & CF_LOGIN))
        {
            failconn(T("CON"), T("Connect"), T("Logins Disabled"), d, R_GAMEDOWN, player, FC_CONN_DOWN,
                g_dc.downmotd_msg, command, user, password, cmdsave);
            return false;
        }
        else
        {
            failconn(T("CON"), T("Connect"), T("Game Full"), d, R_GAMEFULL, player, FC_CONN_FULL,
                g_dc.fullmotd_msg, command, user, password, cmdsave);
            return false;
        }
    }
    else if (strncmp(reinterpret_cast<char*>(command), "cr", 2) == 0)
    {
        // Enforce game down.
        //
        if (!(g_dc.control_flags & CF_LOGIN))
        {
            failconn(T("CRE"), T("Create"), T("Logins Disabled"), d, R_GAMEDOWN, NOTHING, FC_CONN_DOWN,
                g_dc.downmotd_msg, command, user, password, cmdsave);
            return false;
        }

        // Enforce max #players.  Match the CONNECT path: admit only when
        // nplayers < max_players.  The old `>` allowed CREATE at the exact
        // cap (nplayers == max_players), so the new account connected at
        // cap+1 (#1806).  Negative max_players remains unlimited.
        //
        if (g_dc.max_players < 0)
        {
            nplayers = g_dc.max_players - 1;
        }
        else
        {
            nplayers = 0;
            for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
            {
                DESC* d2 = *it;
                if (d2->flags & DS_CONNECTED)
                {
                    nplayers++;
                }
            }
        }
        if (nplayers >= g_dc.max_players)
        {
            // At or over capacity — reject (same ceiling as CONNECT).
            //
            failconn(T("CRE"), T("Create"), T("Game Full"), d,
                R_GAMEFULL, NOTHING, FC_CONN_FULL,
                g_dc.fullmotd_msg, command, user, password,
                cmdsave);
            return false;
        }
        if (host_info & HI_REGISTER)
        {
            fcache_dump(d, FC_CREA_REG);
        }
        else
        {
            const UTF8 *pmsg;
            g_pIPlayerSession->CreatePlayer(user, password,
                NOTHING, false, &player, &pmsg);
            if (player == NOTHING)
            {
                queue_write(d, pmsg);
                queue_write(d, T("\r\n"));
                STARTLOG(LOG_SECURITY | LOG_PCREATES, "CON", "BAD");
                buff = alloc_lbuf("check_conn.LOG.badcrea");
                mux_sprintf(buff, LBUF_SIZE, T("[%llu/%s] Create of ‘%s’ failed"), static_cast<unsigned long long>(d->socket), d->addr, user);
                g_pILog->log_text(buff);
                free_lbuf(buff);
                ENDLOG;
            }
            else
            {
                g_pIPlayerSession->AddToPublicChannel(player);
                g_pIPlayerSession->AddToPlayerChannels(player);
                STARTLOG(LOG_LOGIN | LOG_PCREATES, "CON", "CREA");
                buff = alloc_mbuf("check_conn.LOG.create");
                mux_sprintf(buff, MBUF_SIZE, T("[%llu/%s] Created "), static_cast<unsigned long long>(d->socket), d->addr);
                g_pILog->log_text(buff);
                g_pILog->log_name(player);
                free_mbuf(buff);
                ENDLOG;
                drv_MoveObject(player, g_dc.start_room);
                d->flags |= DS_CONNECTED;
                d->connected_at.GetUTC();
                d->player = player;
                fcache_dump(d, FC_CREA_NEW);

                {
                    desc_addhash(d);
                    bool isPueblo = (d->flags & DS_PUEBLOCLIENT) != 0;
                    bool isSusp = g_access_list.isSuspect(&d->address);
                    UTF8 crea_host[MBUF_SIZE];
                    d->address.ntop(crea_host, sizeof(crea_host));
                    int timeout = g_dc.idle_timeout;
                    refusal_log_flush();
                    g_pIPlayerSession->AnnounceConnect(player, 1,
                        isPueblo, isSusp, d->addr, d->username,
                        crea_host, &timeout, &d->connlog_id);
                    d->timeout = timeout;
                }
            }
        }
    }
    else
    {
        welcome_user(d);
        STARTLOG(LOG_LOGIN | LOG_SECURITY, "CON", "BAD");
        buff = alloc_mbuf("check_conn.LOG.bad");
        size_t nmsg = strlen(reinterpret_cast<const char *>(msg));
        if (150 < nmsg)
        {
            // Do not cut a character in two.
            //
            nmsg = 150;
            while (  0 < nmsg
                  && 0x80 == (msg[nmsg] & 0xC0))
            {
                nmsg--;
            }
            msg[nmsg] = '\0';
        }
        mux_sprintf(buff, MBUF_SIZE, T("[%llu/%s] Failed connect: ‘%s’"), static_cast<unsigned long long>(d->socket), d->addr, msg);
        g_pILog->log_text(buff);
        free_mbuf(buff);
        ENDLOG;
    }
    free_lbuf(command);
    free_lbuf(user);
    free_lbuf(password);

    g_debug_cmd = cmdsave;
    return true;
}

static void do_logged_out_internal(DESC *d, int key, const UTF8 *arg)
{
    switch (key)
    {
    case CMD_QUIT:

        ganl_close_connection(d, R_QUIT);
        break;

    case CMD_LOGOUT:

        ganl_close_connection(d, R_LOGOUT);
        break;

    case CMD_WHO:
    case CMD_DOING:
    case CMD_SESSION:
        dump_users(d, arg, key);
        break;

    case CMD_PREFIX:

        set_userstring(&d->output_prefix, arg);
        break;

    case CMD_SUFFIX:

        set_userstring(&d->output_suffix, arg);
        break;

    case CMD_HELP:

        fcache_dump(d, FC_CONN_HELP);
        break;

    case CMD_INFO:

        dump_info(d);
        break;

    case CMD_PUEBLOCLIENT:

        // Set the descriptor's flag.
        //
        d->flags |= DS_PUEBLOCLIENT;

        queue_string(d, g_dc.pueblo_msg);
        queue_write_LEN(d, T("\r\n"), 2);
        break;

    default:

        {
            // 64 KB to format one log line, in the branch that is not
            // supposed to be reachable -- but the frame is reserved on entry,
            // so every logged-out command (QUIT, WHO, each connect attempt)
            // paid it.  static keeps it an array, so the sizeof() below is
            // unaffected; safe as static because this path neither recurses
            // nor evaluates, so no two activations are ever live at once.
            //
            static thread_local UTF8 buf[LBUF_SIZE * 2];
            STARTLOG(LOG_BUGS, "BUG", "PARSE");
            mux_sprintf(buf, sizeof(buf), T("Logged-out command with no handler: ‘%s’"), g_debug_cmd);
            g_pILog->log_text(buf);
            ENDLOG;
        }
    }
}

void do_command(DESC *d, UTF8 *command)
{
    const UTF8 *cmdsave = g_debug_cmd;
    g_debug_cmd = T("< do_command >");

    if (d->flags & DS_CONNECTED)
    {
        // Normal logged-in command processing.
        //
        d->command_count++;
        if (d->output_prefix)
        {
            queue_string(d, d->output_prefix);
            queue_write_LEN(d, T("\r\n"), 2);
        }
        // The command may end this connection, and then d is not safe to use.
        //
        const dbref player = d->player;
        drv_PrepareForCommand(player);

        CLinearTimeAbsolute ltaBegin;
        ltaBegin.GetUTC();
        alarm_clock.set(CLinearTimeDelta(g_dc.max_cmdsecs));

        UTF8 *log_cmdbuf = drv_ProcessCommand(player, player, player,
            0, true, command, nullptr, 0);

        CLinearTimeAbsolute ltaEnd;
        ltaEnd.GetUTC();
        if (alarm_clock.alarmed)
        {
            notify(player, M_("GAME: Expensive activity abbreviated."));

            // Same exemption as the queue-side guard in cque.cpp: use
            // Wizard() (via drv_Wizard — owner inheritance), not the raw
            // WIZARD bit.  The command was already abbreviated mid-run, so
            // the HALT only quarantines future work. Don't dark a wizard
            // whose next typed command is often the fix.
            if (!drv_Wizard(player))
            {
                drv_HaltQueue(player, NOTHING);
                drv_s_Flags(player, FLAG_WORD1, drv_Flags(player, FLAG_WORD1) | HALT);
            }
            else
            {
                STARTLOG(LOG_PROBLEMS, "CMD", "CPU");
                g_pILog->log_name_and_loc(player);
                g_pILog->log_text(T(" expensive activity abbreviated; wizard player exempted from HALT"));
                ENDLOG;
            }
        }
        alarm_clock.clear();

        CLinearTimeDelta ltd = ltaEnd - ltaBegin;
        if (ltd > CLinearTimeDelta(g_dc.rpt_cmdsecs))
        {
            STARTLOG(LOG_PROBLEMS, "CMD", "CPU");
            g_pILog->log_name_and_loc(player);
            UTF8 *logbuf = alloc_lbuf("do_command.LOG.cpu");
            mux_sprintf(logbuf, LBUF_SIZE, T(" queued command taking %s secs: "),
                ltd.ReturnSecondsString(4));
            g_pILog->log_text(logbuf);
            free_lbuf(logbuf);
            g_pILog->log_text(log_cmdbuf);
            ENDLOG;
        }

        drv_FinishCommand();
        if (  g_descriptors_map.find(d) != g_descriptors_map.end()
           && d->output_suffix)
        {
            queue_string(d, d->output_suffix);
            queue_write_LEN(d, T("\r\n"), 2);
        }
        g_debug_cmd = cmdsave;
        return;
    }

    // Login screen (logged-out) command processing.
    //

    // Split off the command from the arguments.
    //
    size_t iArg = 0;
    UTF8* cmd_argument = command;
    while (  '\0' != command[iArg]
          && !mux_isspace(command[iArg]))
    {
        iArg++;
        cmd_argument++;
    }

    // Look up the command in the logged-out command table.
    //
    auto it_logout = g_logout_cmd_htab.find(std::vector<UTF8>(command, command + iArg));
    NAMETAB *cp = (it_logout != g_logout_cmd_htab.end()) ? static_cast<NAMETAB*>(it_logout->second) : nullptr;
    if (cp == nullptr)
    {
        // Not in the logged-out command table, so maybe a connect attempt.
        //
        drv_PrepareForCommand(NOTHING);
        g_debug_cmd = cmdsave;
        check_connect(d, command);
        return;
    }

    // The command was in the logged-out command table. Perform
    // prefix and suffix processing, and invoke the command
    // handler.
    //
    d->command_count++;
    if (!(cp->flag & CMD_NOxFIX))
    {
        if (d->output_prefix)
        {
            queue_string(d, d->output_prefix);
            queue_write_LEN(d, T("\r\n"), 2);
        }
    }
    if (cp->perm != CA_PUBLIC)
    {
        queue_write(d, T("Permission denied.\r\n"));
    }
    else
    {
        g_debug_cmd = cp->name;
        do_logged_out_internal(d, cp->flag & CMD_MASK, cmd_argument);
    }
    // QUIT or LOGOUT will close the connection and cause the
    // descriptor to be freed!
    //
    if (  ((cp->flag & CMD_MASK) != CMD_QUIT)
       && ((cp->flag & CMD_MASK) != CMD_LOGOUT)
       && !(cp->flag & CMD_NOxFIX))
    {
        if (d->output_suffix)
        {
            queue_string(d, d->output_suffix);
            queue_write_LEN(d, T("\r\n"), 2);
        }
    }
    g_debug_cmd = cmdsave;
}

void logged_out1(dbref executor, dbref caller, dbref enactor, int eval, int key, UTF8 *arg, const UTF8 *cargs[], int ncargs)
{
    UNUSED_PARAMETER(caller);
    UNUSED_PARAMETER(enactor);
    UNUSED_PARAMETER(eval);
    UNUSED_PARAMETER(cargs);
    UNUSED_PARAMETER(ncargs);

    // PUEBLOCLIENT affects all the player's connections.
    //
    if (key == CMD_PUEBLOCLIENT)
    {
        const auto range = g_dbref_to_descriptors_map.equal_range(executor);
        for (auto it = range.first; it != range.second; ++it)
        {
            DESC* d = it->second;
            do_logged_out_internal(d, key, arg);
        }
        // Set the player's flag.
        //
        drv_s_Flags(executor, FLAG_WORD2, drv_Flags(executor, FLAG_WORD2) | HTML);
        return;
    }

    // Other logged-out commands affect only the player's most recently
    // used connection.
    //
    DESC* dLatest = nullptr;
    const auto range = g_dbref_to_descriptors_map.equal_range(executor);
    for (auto it = range.first; it != range.second; ++it)
    {
        DESC* d = it->second;
        if (  dLatest == nullptr
           || dLatest->last_time < d->last_time)
        {
            dLatest = d;
        }
    }
    if (dLatest != nullptr)
    {
        do_logged_out_internal(dLatest, key, arg);
    }
}

void logged_out0(dbref executor, dbref caller, dbref enactor, int eval, int key)
{
    UNUSED_PARAMETER(eval);

    logged_out1(executor, caller, enactor, 0, key, const_cast<UTF8 *>(T("")), nullptr, 0);
}

/*
 * @prog 'glues' a user's input to a command. Once executed, the first string
 * input from any of the doer's logged in descriptors, will go into
 * A_PROGMSG, which can be substituted in <command> with %0. Commands already
 * queued by the doer will be processed normally.
 */

void handle_prog(DESC *d, UTF8 *message)
{
    // Allow the player to pipe a command while in interactive mode.
    //
    if (*message == '|')
    {
        do_command(d, message + 1);

        if (d->program_data != nullptr)
        {
            queue_string(d, tprintf(T("%s>%s "), COLOR_INTENSE, COLOR_RESET));

            if (OPTION_YES == us_state(d, TELNET_EOR))
            {
                // Use telnet protocol's EOR command to show prompt.
                //
                const UTF8 aEOR[2] = { NVT_IAC, NVT_EOR };
                queue_write_LEN(d, aEOR, sizeof(aEOR));
            }
            else if (OPTION_YES != us_state(d, TELNET_SGA))
            {
                // Use telnet protocol's GOAHEAD command to show prompt.
                //
                const UTF8 aGoAhead[2] = { NVT_IAC, NVT_GA };
                queue_write_LEN(d, aGoAhead, sizeof(aGoAhead));
            }
        }
        return;
    }
    dbref aowner;
    int aflags;
    UTF8 *cmd = atr_get("handle_prog.1215", d->player, A_PROGCMD, &aowner, &aflags);
    CLinearTimeAbsolute lta;
    drv_WaitQueue(d->program_data->wait_enactor, d->player, d->player,
        AttrTrace(aflags, 0), false, lta, NOTHING, 0,
        cmd,
        1, const_cast<const UTF8**>(&message),
        d->program_data->wait_regs,
        d->program_data->named_wait_regs);

    // Detach program_data from all of this player's descriptors.
    //
    program_data* program = detach_player_program(d->player);
    if (program)
    {
        for (auto& wait_reg : program->wait_regs)
        {
            if (wait_reg)
            {
                RegRelease(wait_reg);
                wait_reg = nullptr;
            }
        }
        NamedRegsClear(program->named_wait_regs);
        MEMFREE(program);
        program = nullptr;
    }
    atr_clr(d->player, A_PROGCMD);
    free_lbuf(cmd);
}

void Task_ProcessCommand(void *arg_voidptr, int arg_iInteger)
{
    UNUSED_PARAMETER(arg_iInteger);

    DESC *d = static_cast<DESC *>(arg_voidptr);
    if (d)
    {
        if (!d->input_queue.empty())
        {
            if (d->quota > 0)
            {
                d->quota--;
                std::string cmd = std::move(d->input_queue.front());
                d->input_queue.pop_front();

                if (!d->input_queue.empty())
                {
                    // There are still commands to process, so schedule another looksee.
                    //
                    drv_DeferImmediateTask(PRIORITY_SYSTEM, Task_ProcessCommand, d, 0);
                }

                d->input_size -= cmd.size();

                // Hysteresis: once the backlog drains below half the cap,
                // clear the throttle so a later flood logs again.  Use a
                // multiply (not divide) so input_limit == 1 does not leave
                // the flag stuck: limit/2 is 0 and size_t never goes negative.
                if (  d->input_throttled
                   && (  0 == d->input_size
                      || d->input_size * 2 < static_cast<size_t>(g_dc.input_limit)))
                {
                    d->input_throttled = false;
                }

                // IDLE command: keep connection alive without resetting idle timer (#590).
                //
                const char *pCmd = cmd.data();
                while (mux_isspace(static_cast<unsigned char>(*pCmd)))
                {
                    pCmd++;
                }
                if (mux_stricmp(reinterpret_cast<const UTF8 *>(pCmd),
                                reinterpret_cast<const UTF8 *>("IDLE")) == 0)
                {
                    if (!d->input_queue.empty())
                    {
                        drv_DeferImmediateTask(PRIORITY_SYSTEM, Task_ProcessCommand, d, 0);
                    }
                    return;
                }

                d->last_time.GetUTC();
                if (d->program_data != nullptr)
                {
                    handle_prog(d, reinterpret_cast<UTF8 *>(cmd.data()));
                }
                else
                {
                    do_command(d, reinterpret_cast<UTF8 *>(cmd.data()));
                }
            }
            else
            {
                // Don't bother looking for more quota until at least this much time has past.
                //
                CLinearTimeAbsolute lsaWhen;
                lsaWhen.GetUTC();

                drv_DeferTask(lsaWhen + CLinearTimeDelta(g_dc.timeslice), PRIORITY_SYSTEM, Task_ProcessCommand, d, 0);
            }
        }
    }
}

FUNCTION(fun_doing)
{
    UNUSED_PARAMETER(caller);
    UNUSED_PARAMETER(enactor);
    UNUSED_PARAMETER(eval);
    UNUSED_PARAMETER(nfargs);
    UNUSED_PARAMETER(cargs);
    UNUSED_PARAMETER(ncargs);

    if (is_rational(fargs[0]))
    {
        const SOCKET s = mux_atoi64(fargs[0]);
        DESC *d = find_desc_by_socket(s);
        if (d)
        {
            if (d->player == executor || drv_Wizard_Who(executor))
            {
                safe_str(d->doing, buff, bufc);
            }
            else
            {
                safe_nothing(buff, bufc);
            }
        }
    }
    else
    {
        const dbref victim = lookup_player(executor, fargs[0], true);
        if (victim == NOTHING)
        {
            safe_str(S_("#-1 PLAYER DOES NOT EXIST"), buff, bufc);
            return;
        }

        if (  drv_Wizard_Who(executor)
           || !(drv_Flags(victim, FLAG_WORD1) & DARK))
        {
            DESC *d = find_desc_by_player(victim);
            if (d)
            {
                safe_str(d->doing, buff, bufc);
                return;
            }
        }
        safe_str(S_("#-1 NOT A CONNECTED PLAYER"), buff, bufc);
    }
}

// ---------------------------------------------------------------------------
// fun_host: Return hostname of player or port descriptor.
// ---------------------------------------------------------------------------
FUNCTION(fun_host)
{
    UNUSED_PARAMETER(caller);
    UNUSED_PARAMETER(enactor);
    UNUSED_PARAMETER(eval);
    UNUSED_PARAMETER(nfargs);
    UNUSED_PARAMETER(cargs);
    UNUSED_PARAMETER(ncargs);

    if (!drv_Wizard_Who(executor))
    {
        safe_noperm(buff, bufc);
        return;
    }

    const bool isPort = is_rational(fargs[0]);
    DESC* d = nullptr;
    if (isPort)
    {
        const SOCKET s = mux_atoi64(fargs[0]);
        d = find_desc_by_socket(s);
    }
    else
    {
        const dbref victim = lookup_player(executor, fargs[0], true);
        if (victim == NOTHING)
        {
            safe_str(S_("#-1 PLAYER DOES NOT EXIST"), buff, bufc);
            return;
        }
        d = find_desc_by_player(victim);
    }
    if (d)
    {
        const UTF8 *hostname = ((d->username[0] != '\0') ?
                                    tprintf(T("%s@%s"), d->username, d->addr) : d->addr);
        safe_str(hostname, buff, bufc);
        return;
    }
    if (isPort)
    {
        safe_str(S_("#-1 NOT AN ACTIVE PORT"), buff, bufc);
    }
    else
    {
        safe_str(S_("#-1 NOT A CONNECTED PLAYER"), buff, bufc);
    }
}



// ---------------------------------------------------------------------------
// fun_siteinfo: Return special site flags of player or port descriptor.
//               Same output as wizard-accessible WHO.
// ---------------------------------------------------------------------------
FUNCTION(fun_siteinfo)
{
    UNUSED_PARAMETER(caller);
    UNUSED_PARAMETER(enactor);
    UNUSED_PARAMETER(eval);
    UNUSED_PARAMETER(nfargs);
    UNUSED_PARAMETER(cargs);
    UNUSED_PARAMETER(ncargs);

    if (!drv_Wizard_Who(executor))
    {
        safe_noperm(buff, bufc);
        return;
    }

    const bool isPort = is_rational(fargs[0]);
    DESC* d = nullptr;
    if (isPort)
    {
        const SOCKET s = mux_atoi64(fargs[0]);
        d = find_desc_by_socket(s);
    }
    else
    {
        const dbref victim = lookup_player(executor, fargs[0], true);
        if (victim == NOTHING)
        {
            safe_str(S_("#-1 PLAYER DOES NOT EXIST"), buff, bufc);
            return;
        }
        d = find_desc_by_player(victim);
    }

    if (d)
    {
        int host_info = g_access_list.check(&d->address);
        if (host_info & HI_FORBID)
        {
            safe_chr('F', buff, bufc);
        }
        if (host_info & HI_REGISTER)
        {
            safe_chr('R', buff, bufc);
        }
        if (host_info & HI_SUSPECT)
        {
            safe_chr('+', buff, bufc);
        }
        if (host_info & HI_NOGUEST)
        {
            safe_chr('G', buff, bufc);
        }
        return;
    }

    if (isPort)
    {
        safe_str(S_("#-1 NOT AN ACTIVE PORT"), buff, bufc);
    }
    else
    {
        safe_str(S_("#-1 NOT A CONNECTED PLAYER"), buff, bufc);
    }
}


mux_subnets::mux_subnets()
{
    msnRoot = nullptr;
}

mux_subnets::~mux_subnets()
{
    delete msnRoot;
}

// The control bits belonging to each group, indexed by HCG_*.
//
static const unsigned long g_ulGroupMask[HCG_COUNT] =
{
    HC_PERMIT|HC_REGISTER|HC_FORBID,    // HCG_PERMIT
    HC_NOSITEMON|HC_SITEMON,            // HCG_SITEMON
    HC_NOGUEST|HC_GUEST,                // HCG_GUEST
    HC_SUSPECT|HC_TRUST                 // HCG_SUSPECT
};

// The member of each group that EXEMPTS rather than restricts.  Exempting
// rules engage only while UNDER their threshold; restricting rules engage at
// or above it.
//
static const unsigned long g_ulGroupExempting[HCG_COUNT] =
{
    HC_PERMIT,      // HCG_PERMIT
    HC_SITEMON,     // HCG_SITEMON
    HC_GUEST,       // HCG_GUEST
    HC_TRUST        // HCG_SUSPECT
};

mux_subnet_node::mux_subnet_node(mux_subnet *msn_arg, unsigned long ulControl_arg,
                                 unsigned long ulThreshold_arg)
{
    msn = msn_arg;
    pnLeft = nullptr;
    pnInside = nullptr;
    pnRight = nullptr;
    ulControl = ulControl_arg;

    // A node is built from one *_site directive, so the threshold applies
    // only to the group that directive names.  Every other group is
    // unthresholded until its own directive arrives.
    //
    for (int i = 0; i < HCG_COUNT; i++)
    {
        ulThreshold[i] = (0 != (ulControl_arg & g_ulGroupMask[i]))
                       ? ulThreshold_arg : 0;
    }
}

mux_subnet_node::~mux_subnet_node()
{
    delete msn;
    delete pnLeft;
    delete pnInside;
    delete pnRight;
}

void mux_subnets::insert(mux_subnet_node **msnRoot, mux_subnet_node *msn_arg)
{
    if (nullptr == *msnRoot)
    {
        *msnRoot = msn_arg;
        return;
    }

    mux_subnet::SubnetComparison ct = (*msnRoot)->msn->compare_to(msn_arg->msn);
    switch (ct)
    {
    case mux_subnet::SubnetComparison::kLessThan:
        insert(&(*msnRoot)->pnRight, msn_arg);
        break;

    case mux_subnet::SubnetComparison::kEqual:
        {
            // Merge flag groups from the new rule onto the existing node.
            // A group the new rule NAMES adopts both its flags and its
            // threshold, so re-applying `forbid_site 10.0.0.0/8 8` after a
            // prior threshold of 4 is not a silent no-op.  Groups the new
            // rule does not name keep their own flags and thresholds: an
            // unrelated `sitemon_site 10.0.0.0/8` must not reset a forbid's
            // threshold to 0 and turn "forbid at 8+" into "forbid always".
            //
            for (int i = 0; i < HCG_COUNT; i++)
            {
                const unsigned long ulMask = g_ulGroupMask[i];
                if (0 != (msn_arg->ulControl & ulMask))
                {
                    (*msnRoot)->ulControl &= ~ulMask;
                    (*msnRoot)->ulControl |= msn_arg->ulControl & ulMask;
                    (*msnRoot)->ulThreshold[i] = msn_arg->ulThreshold[i];
                }
            }

            delete msn_arg;
        }
        break;

    case mux_subnet::SubnetComparison::kContains:
        insert(&(*msnRoot)->pnInside, msn_arg);
        break;

    case mux_subnet::SubnetComparison::kContainedBy:
        {
            msn_arg->pnInside = *msnRoot;
            msn_arg->pnLeft = (*msnRoot)->pnLeft;
            msn_arg->pnRight = (*msnRoot)->pnRight;
            (*msnRoot)->pnLeft = nullptr;
            (*msnRoot)->pnRight = nullptr;
            *msnRoot = msn_arg;
        }
        break;

    case mux_subnet::SubnetComparison::kGreaterThan:
        insert(&(*msnRoot)->pnLeft, msn_arg);
        break;
    }
}

// ---------------------------------------------------------------------------
// Graduated site rules  (RhostMUSH's per-entry connection threshold, ported).
//
// Binary site policy is what makes shared addresses painful: a dorm, a NAT
// gateway, or a household is one address carrying many unrelated players, so
// "register_site the campus" punishes everyone for one abuser and doing
// nothing leaves the site undefended.  A threshold makes the middle
// expressible -- "the dorm is fine until it isn't":
//
//     register_site 192.0.2.0/24 8
//
// says a host in that range may hold up to 7 simultaneous connections
// unbothered, and only from the 8th does registration apply.
//
// Counting is per source key (IPv4 host / IPv6 /64), not per full address
// and not per matching subnet: the subnet selects which rule you land under,
// the key is what is counted.  A NATted dorm is one v4 address; an IPv6
// customer is one /64 — matching the login-fail and connect-rate defenses
// so multi-address v6 hosts cannot undercount a graduated threshold.
//
static int site_connection_count(MUX_SOCKADDR *msa)
{
    int nCons = 0;
    for (DESC *d : g_descriptors_list)
    {
        if (  nullptr != d
           && d->address.same_source_key(*msa))
        {
            nCons++;
        }
    }
    return nCons;
}

// Does one control GROUP of a node engage for this source?
//
// Each group is judged against its own threshold, so a thresholded rule in
// one group never gates -- or is gated by -- an unrelated rule in another.
// Returns false for a group the node does not configure at all.
//
// Within a group, bits that SET an HI_ flag (forbid, register, noguest,
// suspect, nositemon) are restrictions: they engage at or above the
// threshold.  Bits that CLEAR one (permit, guest, trust, sitemon) are
// exemptions: they engage only while BELOW it -- an exemption that
// survived past its own ceiling would not be a threshold at all.  Same
// inversion Rhost applies to permit-side entries.
//
// The connection count is computed at most once per lookup and only when a
// thresholded rule is actually matched, so ACLs that use no thresholds --
// every existing configuration -- pay nothing.
//
static bool node_group_engages(unsigned long ulControl, unsigned long ulThreshold,
                               int iGroup, MUX_SOCKADDR *msa, int *pnCons)
{
    const unsigned long ulBits = ulControl & g_ulGroupMask[iGroup];
    if (0 == ulBits)
    {
        return false;
    }

    if (0 == ulThreshold)
    {
        return true;
    }

    if (*pnCons < 0)
    {
        *pnCons = site_connection_count(msa);
    }

    if (0 != (ulBits & g_ulGroupExempting[iGroup]))
    {
        return static_cast<unsigned long>(*pnCons) < ulThreshold;
    }
    return static_cast<unsigned long>(*pnCons) >= ulThreshold;
}

void mux_subnets::search(mux_subnet_node *msnRoot, MUX_SOCKADDR *msa, unsigned long *pulInfo,
    int *pnCons)
{
    if (nullptr == msnRoot)
    {
        return;
    }

    mux_subnet::SubnetComparison ct = msnRoot->msn->compare_to(msa);
    switch (ct)
    {
    case mux_subnet::SubnetComparison::kLessThan:
        search(msnRoot->pnRight, msa, pulInfo, pnCons);
        break;

    case mux_subnet::SubnetComparison::kContains:
        // Each control group is gated by its OWN threshold.  A group under
        // (or over) its threshold contributes nothing; the others still
        // apply, and rules nested inside are evaluated regardless.
        //
        if (node_group_engages(msnRoot->ulControl,
                msnRoot->ulThreshold[HCG_PERMIT], HCG_PERMIT, msa, pnCons))
        {
            if (HC_PERMIT & msnRoot->ulControl)
            {
                *pulInfo &= ~(HI_REGISTER|HI_FORBID);
            }
            else if (HC_REGISTER & msnRoot->ulControl)
            {
                *pulInfo |= HI_REGISTER;
            }
            else if (HC_FORBID & msnRoot->ulControl)
            {
                *pulInfo |= HI_FORBID;
            }
        }

        if (node_group_engages(msnRoot->ulControl,
                msnRoot->ulThreshold[HCG_SITEMON], HCG_SITEMON, msa, pnCons))
        {
            if (HC_NOSITEMON & msnRoot->ulControl)
            {
                *pulInfo |= HI_NOSITEMON;
            }
            else if (HC_SITEMON & msnRoot->ulControl)
            {
                *pulInfo &= ~(HI_NOSITEMON);
            }
        }

        if (node_group_engages(msnRoot->ulControl,
                msnRoot->ulThreshold[HCG_GUEST], HCG_GUEST, msa, pnCons))
        {
            if (HC_NOGUEST & msnRoot->ulControl)
            {
                *pulInfo |= HI_NOGUEST;
            }
            else if (HC_GUEST & msnRoot->ulControl)
            {
                *pulInfo &= ~(HI_NOGUEST);
            }
        }

        if (node_group_engages(msnRoot->ulControl,
                msnRoot->ulThreshold[HCG_SUSPECT], HCG_SUSPECT, msa, pnCons))
        {
            if (HC_SUSPECT & msnRoot->ulControl)
            {
                *pulInfo |= HI_SUSPECT;
            }
            else if (HC_TRUST & msnRoot->ulControl)
            {
                *pulInfo &= ~(HI_SUSPECT);
            }
        }

        search(msnRoot->pnInside, msa, pulInfo, pnCons);
        break;

    case mux_subnet::SubnetComparison::kGreaterThan:
        search(msnRoot->pnLeft, msa, pulInfo, pnCons);
        break;

    default:
        break;
    }
}

mux_subnet_node *mux_subnets::rotr(mux_subnet_node *msnRoot)
{
    mux_subnet_node *x = msnRoot->pnLeft;
    msnRoot->pnLeft = x->pnRight;
    x->pnRight = msnRoot;
    return x;
}

mux_subnet_node *mux_subnets::rollallr(mux_subnet_node *msnRoot)
{
    if (nullptr != msnRoot->pnLeft)
    {
        msnRoot->pnLeft = rollallr(msnRoot->pnLeft);
        msnRoot = rotr(msnRoot);
    }
    return msnRoot;
}

mux_subnet_node *mux_subnets::joinlr(mux_subnet_node *a, mux_subnet_node *b)
{
    if (nullptr == b)
    {
        return a;
    }
    b = rollallr(b);
    b->pnLeft = a;
    return b;
}

mux_subnet_node *mux_subnets::remove(mux_subnet_node *msnRoot, mux_subnet *msn_arg)
{
    if (nullptr == msnRoot)
    {
        return nullptr;
    }
    mux_subnet::SubnetComparison ct = msnRoot->msn->compare_to(msn_arg);
    switch (ct)
    {
    case mux_subnet::SubnetComparison::kLessThan:
        msnRoot->pnRight = remove(msnRoot->pnRight, msn_arg);
        break;

    case mux_subnet::SubnetComparison::kEqual:
        {
            mux_subnet_node *pnLeft = msnRoot->pnLeft;
            mux_subnet_node *pnRight = msnRoot->pnRight;
            msnRoot->pnLeft = nullptr;
            msnRoot->pnRight = nullptr;
            // pnInside is intentionally left attached — the
            // destructor will recursively delete contained subnets.
            //
            delete msnRoot;
            msnRoot = joinlr(pnLeft, pnRight);
        }
        break;

    case mux_subnet::SubnetComparison::kContains:
        msnRoot->pnInside = remove(msnRoot->pnInside, msn_arg);
        break;

    case mux_subnet::SubnetComparison::kContainedBy:
        {
            // The current node is within the range being reset.
            // Delete it and its inside subtree, but left/right
            // siblings may be outside the range — detach them,
            // recurse to remove any that are also contained,
            // then rejoin the survivors.
            //
            mux_subnet_node *pnLeft = msnRoot->pnLeft;
            mux_subnet_node *pnRight = msnRoot->pnRight;
            msnRoot->pnLeft = nullptr;
            msnRoot->pnRight = nullptr;
            delete msnRoot;
            pnLeft = remove(pnLeft, msn_arg);
            pnRight = remove(pnRight, msn_arg);
            msnRoot = joinlr(pnLeft, pnRight);
        }
        break;

    case mux_subnet::SubnetComparison::kGreaterThan:
        msnRoot->pnLeft = remove(msnRoot->pnLeft, msn_arg);
        break;
    }
    return msnRoot;
}

bool mux_subnets::permit(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_PERMIT, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::registered(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_REGISTER, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::forbid(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_FORBID, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::nositemon(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_NOSITEMON, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::sitemon(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_SITEMON, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::noguest(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_NOGUEST, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::guest(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_GUEST, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::suspect(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_SUSPECT, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::trust(mux_subnet *msn_arg, unsigned long ulThreshold)
{
    mux_subnet_node *msn = new mux_subnet_node(msn_arg, HC_TRUST, ulThreshold);
    insert(&msnRoot, msn);
    return true;
}

bool mux_subnets::reset(mux_subnet *msn_arg)
{
    msnRoot = remove(msnRoot, msn_arg);
    return true;
}

static struct access_keyword
{
    unsigned long  m;
    int            g;
    const UTF8    *s;
} access_keywords[] =
{
    { HC_PERMIT,     HCG_PERMIT,  T("Permit")    },
    { HC_REGISTER,   HCG_PERMIT,  T("Register")  },
    { HC_FORBID,     HCG_PERMIT,  T("Forbid")    },
    { HC_NOSITEMON,  HCG_SITEMON, T("NoSiteMon") },
    { HC_SITEMON,    HCG_SITEMON, T("SiteMon")   },
    { HC_NOGUEST,    HCG_GUEST,   T("NoGuest")   },
    { HC_GUEST,      HCG_GUEST,   T("Guest")     },
    { HC_SUSPECT,    HCG_SUSPECT, T("Suspect")   },
    { HC_TRUST,      HCG_SUSPECT, T("Trust")     },
};

void mux_subnets::listinfo(dbref player, UTF8 *sLine, UTF8 *sAddress, UTF8 *sControl, mux_subnet_node *p)
{
    if (nullptr == p)
    {
        return;
    }
    listinfo(player, sLine, sAddress, sControl, p->pnLeft);

    int nLeadingBits;
    p->msn->listinfo(sLine, &nLeadingBits);

    bool fFirst = true;
    UTF8* bufc = sControl;
    for (size_t i = 0; i < sizeof(access_keywords)/sizeof(access_keywords[0]); i++)
    {
        if (p->ulControl & access_keywords[i].m)
        {
            if (fFirst)
            {
                fFirst = false;
            }
            else
            {
                safe_chr(' ', sControl, &bufc);
            }

            safe_str(access_keywords[i].s, sControl, &bufc);

            // Annotate each control with ITS OWN group's threshold, so an
            // admin can tell "Forbid" from "Forbid once 8 connections are
            // up" even when several groups carrying different thresholds
            // share one subnet.  Restricting controls engage at >= N;
            // exempting ones (permit/sitemon/guest/trust) engage only while
            // under N -- print that direction explicitly.
            //
            const unsigned long ulThreshold =
                p->ulThreshold[access_keywords[i].g];
            if (0 != ulThreshold)
            {
                const bool bExempting = 0 != (access_keywords[i].m
                    & g_ulGroupExempting[access_keywords[i].g]);

                safe_str(bExempting ? T(" (while under ") : T(" (at "),
                    sControl, &bufc);
                safe_ltoa(static_cast<long>(ulThreshold), sControl, &bufc);
                safe_str(bExempting ? T(" conns)") : T("+ conns)"),
                    sControl, &bufc);
            }
        }
    }
    *bufc = '\0';

    // Site access row (#1667 Phase 4 C2): address 50 + freeform status.
    //
    static const size_t kSiteAddrCols = 50;
    mux_sprintf(sAddress, LBUF_SIZE, T("%s/%d"), sLine, nLeadingBits);
    {
        size_t pos = 0;
        pos = mux_table_append_ljust(sLine, LBUF_SIZE, pos, sAddress, kSiteAddrCols);
        pos = mux_table_append_bytes(sLine, LBUF_SIZE, pos, " ");
        pos = mux_table_append_bytes(sLine, LBUF_SIZE, pos,
            reinterpret_cast<const char *>(sControl));
    }
    notify(player, sLine);

    listinfo(player, sLine, sAddress, sControl, p->pnInside);
    listinfo(player, sLine, sAddress, sControl, p->pnRight);
}

void mux_subnets::listinfo(dbref player)
{
    static const size_t kSiteAddrCols = 50;

    notify(player, M_("----- Site Access -----"));
    {
        UTF8 header[LBUF_SIZE];
        size_t pos = 0;
        pos = mux_table_append_ljust(header, sizeof(header), pos,
            M_("Address"), kSiteAddrCols);
        pos = mux_table_append_bytes(header, sizeof(header), pos, " ");
        pos = mux_table_append_bytes(header, sizeof(header), pos,
            reinterpret_cast<const char *>(M_("Status")));
        notify(player, header);
    }

    UTF8 *sAddress = alloc_lbuf("list_sites.addr");
    UTF8 *sControl = alloc_lbuf("list_sites.control");
    UTF8 *sLine = alloc_lbuf("list_sites.line");

    listinfo(player, sLine, sAddress, sControl, msnRoot);

    free_lbuf(sLine);
    free_lbuf(sControl);
    free_lbuf(sAddress);
}

int mux_subnets::check(MUX_SOCKADDR *msa)
{
    unsigned long ulInfo = HI_PERMIT;
    int nCons = -1;
    search(msnRoot, msa, &ulInfo, &nCons);
    return ulInfo;
}

bool mux_subnets::isRegistered(MUX_SOCKADDR *msa)
{
    unsigned long ulInfo = HI_PERMIT;
    int nCons = -1;
    search(msnRoot, msa, &ulInfo, &nCons);
    return 0 != (ulInfo & HI_REGISTER);
}

bool mux_subnets::isForbid(MUX_SOCKADDR *msa)
{
    unsigned long ulInfo = HI_PERMIT;
    int nCons = -1;
    search(msnRoot, msa, &ulInfo, &nCons);
    return 0 != (ulInfo & HI_FORBID);
}

bool mux_subnets::isSuspect(MUX_SOCKADDR *msa)
{
    unsigned long ulInfo = HI_PERMIT;
    int nCons = -1;
    search(msnRoot, msa, &ulInfo, &nCons);
    return 0 != (ulInfo & HI_SUSPECT);
}

#if defined(HAVE_WORKING_FORK)
// TLS, WebSocket and a protocol which is not known yet have a state inside the
// process, so these connections cannot go on in the next one.
//
static bool survives_restart(const DESC *d)
{
#ifdef UNIX_SSL
    if (d->ss != SocketState::Accepted)
    {
        return false;
    }
#endif
    return !IS_INVALID_SOCKET(d->socket)
        && 0 == (d->flags & (DS_TLS | DS_WEBSOCKET | DS_WEBSOCKET_HS | DS_NEED_PROTO));
}

// This is also used after a crash, so it must not allocate memory or log.
//
static void write_restart_db(FILE *f, bool bPanic)
{
    const int version = 5;
    mux_fprintf(f, T("+V%d\n"), version);
    putref(f, num_main_game_ports);
    for (int i = 0; i < num_main_game_ports; i++)
    {
        putref(f, main_game_ports[i].msa.port());
        putref(f, main_game_ports[i].socket);
#ifdef UNIX_SSL
        putref(f, main_game_ports[i].fSSL ? 1 : 0);
#else
        putref(f, 0);
#endif
    }
    // Query engine-owned state for restart file.
    //
    CLinearTimeAbsolute ltaStart;
    UTF8 doingHdr[SIZEOF_DOING_STRING];
    int nRecordPlayers = 0;
    g_pIGameEngine->GetStartTime(&ltaStart);
    g_pIGameEngine->GetDoingHdr(doingHdr, sizeof(doingHdr));
    g_pIGameEngine->GetRecordPlayers(&nRecordPlayers);
    unsigned int nRestartCount = 0;
    g_pIGameEngine->GetRestartCount(&nRestartCount);
    putref64(f, ltaStart.ReturnSeconds());
    putstring(f, doingHdr);
    putref(f, nRecordPlayers);
    putref(f, nRestartCount);
    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); ++it)
    {
        DESC *d = *it;
        if (bPanic && !survives_restart(d))
        {
            continue;
        }
        putref(f, d->socket);
        putref(f, d->flags);
        putref64(f, d->connected_at.ReturnSeconds());
        putref(f, d->command_count);
        putref(f, d->timeout);
        putref(f, d->negotiated_encoding + 1);  // 0 in older files.
        putref(f, d->player);
        putref64(f, d->last_time.ReturnSeconds());
        putref(f, d->raw_input_state);
        putref(f, d->raw_codepoint_state);

        for (int stateloop = 0; stateloop < DESC::NVT_TABLE_SIZE; stateloop++) {
            putref(f, d->nvt_him_state[stateloop]);
            putref(f, d->nvt_us_state[stateloop]);
        }

        putref(f, d->height);
        putref(f, d->width);
        putstring(f, d->ttype);
        putref(f, d->encoding);
        putstring(f, d->output_prefix);
        putstring(f, d->output_suffix);
        putstring(f, d->addr);
        putstring(f, d->doing);
        putstring(f, d->username);
    }
    putref(f, 0);
}

/* ---------------------------------------------------------------------------
 * dump_restart_db: Writes out socket information.
 */
bool dump_restart_db(void)
{
    FILE *f;

    // Publish only a file that was written completely (#2041).
    //
    // stdio surfaces a failed write at flush time, not at the putref() that
    // filled the buffer, and nothing here used to look.  So a dump that ran
    // out of disk left a file with a valid header and a truncated body and
    // returned normally.  getref() reads EOF as 0 rather than failing, so the
    // successor restored num_main_game_ports == 0, bound no listener, and
    // exited with "No GANL listeners successfully started" -- @restart on a
    // full disk made the game disappear.
    //
    // Written under a temporary name and renamed only once the writes are
    // confirmed.  rename() is atomic within a filesystem, so no reader can
    // observe a partial file.  On failure nothing is published: load_restart_db()
    // removes restart.db once it has consumed it, so there is no stale
    // generation to fall back onto and the successor cold starts -- sessions
    // are lost, which is the honest outcome when their state could not be
    // written, but the game comes up.
    //
    if (!mux_fopen(&f, T("restart.db.tmp"), T("wb")))
    {
        STARTLOG(LOG_ALWAYS, "RST", "DUMP");
        g_pILog->log_text(T("Could not create restart.db.tmp; the restart will be declined."));
        ENDLOG;
        return false;
    }
    write_restart_db(f, false);

    // fflush first: mux_fclose() returns void, so a flush failure inside it
    // would be invisible.  Checking ferror() as well catches an error that
    // was already latched by an earlier buffer flush.
    //
    const bool bWritten = (0 == fflush(f)) && (0 == ferror(f));
    mux_fclose(f);

    if (  !bWritten
       || 0 != rename("restart.db.tmp", "restart.db"))
    {
        STARTLOG(LOG_ALWAYS, "RST", "DUMP");
        UTF8 *buf = alloc_lbuf("dump_restart_db.LOG");
        mux_sprintf(buf, LBUF_SIZE,
            T("Could not write restart.db (%s); no session state was saved and the restart will be declined. The game keeps running; TLS and WebSocket sessions were already dropped in preparation and will not come back."),
            bWritten ? T("rename failed") : T("write failed"));
        g_pILog->log_text(buf);
        free_lbuf(buf);
        ENDLOG;
        remove("restart.db.tmp");
        return false;
    }
    return true;
}

// After a crash, the memory may be damaged, and locks may be held, also the one
// of malloc().  So, what is needed then is made now.
//
static FILE *panic_file = nullptr;

void panic_prepare(void)
{
    static char buffer[65536];
    if (  nullptr == panic_file
       && mux_fopen(&panic_file, T("/dev/null"), T("wb")))
    {
        setvbuf(panic_file, buffer, _IOFBF, sizeof(buffer));
        fcntl(fileno(panic_file), F_SETFD, FD_CLOEXEC);
    }
}

// fork() waits for the lock of malloc(), which the crashed code may hold.
//
pid_t panic_fork(void)
{
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
    return _Fork();
#else
    return fork();
#endif
#else
    return fork();
#endif
}

static void panic_send(const DESC *d, const UTF8 *pText)
{
    // Players whose client does not use UTF-8 get the ASCII part only.
    //
    char line[GBUF_SIZE + 100];
    size_t n = 0;
    for (const UTF8 *p = T("\r\nGAME: "); '\0' != *p; p++)
    {
        line[n++] = static_cast<char>(*p);
    }
    for (; '\0' != *pText && n < sizeof(line) - 2; pText++)
    {
        if (*pText < 0x80 || CHARSET_UTF8 == d->encoding)
        {
            line[n++] = static_cast<char>(*pText);
        }
    }
    line[n++] = '\r';
    line[n++] = '\n';
    (void)!send(d->socket, line, n, MSG_DONTWAIT);
}

static void panic_child(int fdReport, const UTF8 *pSignal)
{
    const int fd = open("restart.db.tmp", O_WRONLY|O_CREAT|O_TRUNC, 0600);
    if (  nullptr == panic_file
       || fd < 0
       || dup2(fd, fileno(panic_file)) < 0)
    {
        _exit(1);
    }
    g_GanlAdapter.record_listeners_for_restart();
    write_restart_db(panic_file, true);
    if (  0 != fflush(panic_file)
       || 0 != ferror(panic_file)
       || 0 != rename("restart.db.tmp", "restart.db"))
    {
        _exit(1);
    }

    // The next process gets only the sockets which are named here.
    //
    for (int i = 0; i < num_main_game_ports; i++)
    {
        const int s = static_cast<int>(main_game_ports[i].socket);
        (void)!write(fdReport, &s, sizeof(s));
    }
    for (const DESC *d : g_descriptors_list)
    {
        if (survives_restart(d))
        {
            const int s = static_cast<int>(d->socket);
            (void)!write(fdReport, &s, sizeof(s));
        }
    }

    UTF8 text[SBUF_SIZE + 50];
    UTF8 *p = text;
    for (const UTF8 *q : { T("Fatal signal "), pSignal, T(" caught, restarting.") })
    {
        while ('\0' != *q && p < text + sizeof(text) - 1)
        {
            *p++ = *q++;
        }
    }
    *p = '\0';
    for (const DESC *d : g_descriptors_list)
    {
        if (survives_restart(d))
        {
            panic_send(d, text);
            if ('\0' != g_dc.crash_msg[0])
            {
                panic_send(d, g_dc.crash_msg);
            }
        }
    }
    _exit(0);
}

// Called by the signal handler after a crash, before the next process starts.
// A child does the work, because it may crash again, or never end.  Then, the
// game starts without the connections.
//
void panic_save_connections(const UTF8 *pSignal)
{
    int fds[2];
    if (0 != pipe(fds))
    {
        return;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    const pid_t child = panic_fork();
    if (0 == child)
    {
        for (int sig : { SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL })
        {
            signal(sig, SIG_DFL);
        }

        // The signal which is handled now is blocked.
        //
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        panic_child(fds[1], pSignal);
    }
    close(fds[1]);

    bool bSaved = false;
    const struct timespec slice = { 0, 10000000 };
    for (int i = 0; 0 < child && i < 300; i++)
    {
        int s;
        while (sizeof(s) == read(fds[0], &s, sizeof(s)))
        {
            const int flags = fcntl(s, F_GETFD);
            if (0 <= flags)
            {
                fcntl(s, F_SETFD, flags & ~FD_CLOEXEC);
            }
        }
        if (bSaved)
        {
            break;
        }

        int status = 0;
        const pid_t pid = waitpid(child, &status, WNOHANG);
        if (pid == child)
        {
            if (!WIFEXITED(status) || 0 != WEXITSTATUS(status))
            {
                break;
            }

            // Once more for the rest of the pipe.
            //
            bSaved = true;
            continue;
        }
        nanosleep(&slice, nullptr);
    }
    close(fds[0]);
    if (!bSaved)
    {
        if (0 < child)
        {
            kill(child, SIGKILL);
        }
        unlink("restart.db.tmp");
        unlink("restart.db");
    }
}

void load_restart_db(void)
{
    FILE *f;
    if (!mux_fopen(&f, T("restart.db"), T("rb")))
    {
        g_restarting = false;
        return;
    }
    g_restarting = true;

    char buf[8];
    if (  nullptr == fgets(buf, 3, f)
       || strncmp(buf, "+V", 2) != 0)
    {
        mux_fclose(f);
        g_restarting = false;
        return;
    }
    int version = getref(f);
    if (  1 == version
       || 2 == version
       || 3 == version
       || 4 == version
       || 5 == version)
    {
        // Version 1 started on 2001-DEC-03
        // Version 2 started on 2005-NOV-08
        // Version 3 started on 2007-MAR-09
        // Version 4 started on 2007-AUG-12
        // Version 5 started on 2026-JUL-14 (64-bit connect/idle/start times)
        //
        num_main_game_ports = getref(f);
#ifdef UNIX_SSL
        constexpr int nMaxPorts = MAX_LISTEN_PORTS * 2;
#else
        constexpr int nMaxPorts = MAX_LISTEN_PORTS;
#endif
        if (  num_main_game_ports < 0
           || num_main_game_ports > nMaxPorts)
        {
            mux_fclose(f);
            g_restarting = false;
            return;
        }
        for (int i = 0; i < num_main_game_ports; i++)
        {
            unsigned short usPort = getref(f);
            main_game_ports[i].socket = getref(f);
            socklen_t n = main_game_ports[i].msa.maxaddrlen();
            if (  0 != getsockname(main_game_ports[i].socket, main_game_ports[i].msa.sa(), &n)
               || usPort != main_game_ports[i].msa.port())
            {
                mux_fclose(f);
                g_restarting = false;
                return;
            }

            if (3 <= version)
            {
#ifdef UNIX_SSL
                main_game_ports[i].fSSL = (0 != getref(f));
#else
                // Eat meaningless field.
                (void)getref(f);
#endif
            }
        }
    }
    else
    {
        // The restart file, restart.db, has a version other than 1-5.  You
        // cannot @restart from the previous version to the new version.  Use
        // @shutdown instead.
        //
        mux_fclose(f);
        g_restarting = false;
        return;
    }
    {
        CLinearTimeAbsolute ltaStart;
        ltaStart.SetSeconds(5 <= version ? getref64(f) : getref(f));
        g_pIGameEngine->SetStartTime(ltaStart);
    }

    size_t nBuffer;
    UTF8 *pBuffer = reinterpret_cast<UTF8 *>(getstring_noalloc(f, true, &nBuffer));
    if (version < 3)
    {
        // Convert Latin1 and ANSI to UTF-8 code points.
        //
        pBuffer = ConvertToUTF8(reinterpret_cast<char *>(pBuffer), &nBuffer);
    }
    g_pIGameEngine->SetDoingHdr(pBuffer, nBuffer);

    {
        int nRecPlayers = getref(f);
        if (g_dc.reset_players)
        {
            nRecPlayers = 0;
        }
        g_pIGameEngine->SetRecordPlayers(nRecPlayers);
    }

    if (4 <= version)
    {
        g_pIGameEngine->SetRestartCount(static_cast<unsigned int>(getref(f)) + 1);
    }

    // On any mid-load failure after DESCs have been inserted, tear them all
    // down so we do not leave a half-restarted process (#1043).
    auto abort_restart_load = [&]() {
        for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); )
        {
            DESC *dx = *it;
            ++it;
            if (  nullptr != dx
               && INVALID_SOCKET != dx->socket)
            {
                SOCKET_CLOSE(dx->socket);
                dx->socket = INVALID_SOCKET;
            }
            if (nullptr != dx)
            {
                auto mapIt = g_descriptors_map.find(dx);
                if (mapIt != g_descriptors_map.end())
                {
                    g_descriptors_list.erase(mapIt->second);
                    g_descriptors_map.erase(mapIt);
                }
                if (dx->program_data)
                {
                    // leave program_data cleanup to destroy path if any
                }
                clearstrings(dx);
                freeqs(dx);
                destroy_desc(dx);
                free_desc(dx);
            }
        }
        mux_fclose(f);

        // Close the listener fds inherited across exec (loaded into
        // main_game_ports[] above).  Clearing g_restarting sends
        // ganl_initialize() down the fresh-start branch, which binds new
        // listeners on these same ports; leaving the inherited fds open and
        // bound makes that bind() fail with EADDRINUSE (#1043).  Discard them
        // so the fresh start can rebind cleanly (num_main_game_ports is reset
        // when the fresh listeners are (re)populated).
        for (int i = 0; i < num_main_game_ports; i++)
        {
            if (INVALID_SOCKET != main_game_ports[i].socket)
            {
                SOCKET_CLOSE(main_game_ports[i].socket);
                main_game_ports[i].socket = INVALID_SOCKET;
            }
        }
        g_restarting = false;
    };

    int val;
    DESC *d;
    while ((val = getref(f)) != 0)
    {
        d = alloc_desc("restart");
        if (nullptr == d)
        {
            abort_restart_load();
            return;
        }
        init_desc(d);
        // pool_alloc only zeros the first unsigned; zero process-local fields
        // that cannot survive exec and must not be garbage (#1039).
        d->ws = nullptr;
        d->retries_left = g_dc.retry_limit;
        d->charset_request_pending = false;
        d->gmcp_enabled = false;
        d->sbOverflow = false;              // #1131
        d->ss = SocketState::Accepted;
        d->socket = val;
        d->flags = getref(f);
        // Protocol state cannot survive exec; strip if prepare_for_restart
        // missed any (defense in depth for #1040/#1041).
        d->flags &= ~(DS_TLS | DS_WEBSOCKET | DS_WEBSOCKET_HS | DS_NEED_PROTO);
        d->connected_at.SetSeconds(5 <= version ? getref64(f) : getref(f));
        d->command_count = getref(f);
        d->timeout = getref(f);
        const int iNegotiated = getref(f);
        d->player = getref(f);
        d->last_time.SetSeconds(5 <= version ? getref64(f) : getref(f));
        for (int i = 0; i < 256; i++)
        {
            d->nvt_him_state[i] = OPTION_NO;
        }
        for (int i = 0; i < 256; i++)
        {
            d->nvt_us_state[i] = OPTION_NO;
        }
        d->raw_codepoint_length = 0;
        d->ttype = nullptr;
        d->encoding = g_dc.default_charset;
        d->negotiated_encoding = g_dc.default_charset;
        // Restore peer sockaddr for site policy / same_source_key (#1039).
        //
        // d->address is the only field here rebuilt from the live socket
        // rather than from the restart file, so a failure is not recoverable
        // by reading further.  Record it and drop the descriptor after the
        // record is fully parsed (#1141) -- the file is a sequential stream,
        // so bailing out here would desynchronize every descriptor after it.
        bool bHaveSockAddr = true;
        {
            socklen_t n = static_cast<socklen_t>(d->address.maxaddrlen());
            if (0 != getpeername(d->socket, d->address.sa(), &n))
            {
                std::memset(d->address.sa(), 0, d->address.maxaddrlen());
                bHaveSockAddr = false;
            }
        }
        if (3 <= version)
        {
            d->raw_input_state              = getref(f);
            d->raw_codepoint_state          = getref(f);
            for (int stateloop = 0; stateloop < DESC::NVT_TABLE_SIZE; stateloop++)
            {
                d->nvt_him_state[stateloop] = getref(f);
                d->nvt_us_state[stateloop] = getref(f);
            }

            d->height = getref(f);
            if (d->height < 1 || d->height > 512)
            {
                d->height = 24;
            }
            d->width = getref(f);
            if (d->width < 1 || d->width > 512)
            {
                d->width = 78;
            }

            size_t nBuffer;
            char *temp = reinterpret_cast<char *>(getstring_noalloc(f, true, &nBuffer));
            if ('\0' != temp[0])
            {
                d->ttype = reinterpret_cast<UTF8 *>(MEMALLOC(nBuffer+1));
                if (d->ttype)
                {
                    memcpy(d->ttype, temp, nBuffer + 1);
                }
            }

            int enc = getref(f);
            if (enc < 0 || enc > 255)
            {
                enc = g_dc.default_charset;
            }
            d->encoding = enc;

            // The encoding of the client, which the ASCII and UNICODE flags
            // can hide, is needed when they are cleared, and after LOGOUT.
            //
            d->negotiated_encoding = (1 <= iNegotiated && iNegotiated <= 256)
                                   ? iNegotiated - 1 : enc;

            // The client does not negotiate again.
            //
            d->gmcp_enabled = (OPTION_YES == d->nvt_us_state[TELNET_GMCP]);
        }
        else if (2 == version)
        {
            d->raw_input_state              = getref(f);
            d->raw_codepoint_state          = CL_PRINT_START_STATE;
            d->nvt_him_state[TELNET_SGA]    = getref(f);
            d->nvt_us_state[TELNET_SGA]     = getref(f);
            d->nvt_him_state[TELNET_EOR]    = getref(f);
            d->nvt_us_state[TELNET_EOR]     = getref(f);
            d->nvt_him_state[TELNET_NAWS]   = getref(f);
            d->nvt_us_state[TELNET_NAWS]    = getref(f);
            d->height = getref(f);
            if (d->height < 1 || d->height > 512)
            {
                d->height = 24;
            }
            d->width = getref(f);
            if (d->width < 1 || d->width > 512)
            {
                d->width = 78;
            }
        }
        else
        {
            d->raw_input_state    = NVT_IS_NORMAL;
            d->raw_codepoint_state= CL_PRINT_START_STATE;
            d->height = 24;
            d->width = 78;
        }

        if (3 <= version)
        {
            // Output Prefix.
            //
            size_t nBufferUnicode;
            UTF8 *pBufferUnicode = reinterpret_cast<UTF8 *>(getstring_noalloc(f, true, &nBufferUnicode));
            if ('\0' != pBufferUnicode[0])
            {
                if (nBufferUnicode >= LBUF_SIZE)
                {
                    nBufferUnicode = LBUF_SIZE - 1;
                }
                d->output_prefix = alloc_lbuf("set_userstring");
                if (nullptr == d->output_prefix)
                {
                    clearstrings(d);
                    freeqs(d);
                    destroy_desc(d);
                    free_desc(d);
                    abort_restart_load();
                    return;
                }
                memcpy(d->output_prefix, pBufferUnicode, nBufferUnicode);
                d->output_prefix[nBufferUnicode] = '\0';
            }
            else
            {
                d->output_prefix = nullptr;
            }

            // Output Suffix
            //
            pBufferUnicode = reinterpret_cast<UTF8 *>(getstring_noalloc(f, true, &nBufferUnicode));
            if ('\0' != pBufferUnicode[0])
            {
                if (nBufferUnicode >= LBUF_SIZE)
                {
                    nBufferUnicode = LBUF_SIZE - 1;
                }
                d->output_suffix = alloc_lbuf("set_userstring");
                if (nullptr == d->output_suffix)
                {
                    clearstrings(d);
                    freeqs(d);
                    destroy_desc(d);
                    free_desc(d);
                    abort_restart_load();
                    return;
                }
                memcpy(d->output_suffix, pBufferUnicode, nBufferUnicode);
                d->output_suffix[nBufferUnicode] = '\0';
            }
            else
            {
                d->output_suffix = nullptr;
            }

            // Host address.
            //
            pBufferUnicode = reinterpret_cast<UTF8 *>(getstring_noalloc(f, true, &nBufferUnicode));
            if (nBufferUnicode >= sizeof(d->addr))
            {
                nBufferUnicode = sizeof(d->addr) - 1;
            }
            memcpy(d->addr, pBufferUnicode, nBufferUnicode);
            d->addr[nBufferUnicode] = '\0';

            // Doing.
            //
            pBufferUnicode = reinterpret_cast<UTF8 *>(getstring_noalloc(f, true, &nBufferUnicode));
            if (nBufferUnicode >= sizeof(d->doing))
            {
                nBufferUnicode = sizeof(d->doing) - 1;
            }
            memcpy(d->doing, pBufferUnicode, nBufferUnicode);
            d->doing[nBufferUnicode] = '\0';

            // User name.
            //
            pBufferUnicode = reinterpret_cast<UTF8 *>(getstring_noalloc(f, true, &nBufferUnicode));
            if (nBufferUnicode >= sizeof(d->username))
            {
                nBufferUnicode = sizeof(d->username) - 1;
            }
            memcpy(d->username, pBufferUnicode, nBufferUnicode);
            d->username[nBufferUnicode] = '\0';
        }
        else
        {
            // Output Prefix.
            //
            size_t nBufferUnicode;
            UTF8  *pBufferUnicode;
            size_t nBufferLatin1;
            char  *pBufferLatin1 = reinterpret_cast<char *>(getstring_noalloc(f, true, &nBufferLatin1));
            if ('\0' != pBufferLatin1[0])
            {
                pBufferUnicode = ConvertToUTF8(pBufferLatin1, &nBufferUnicode);
                if (nBufferUnicode >= LBUF_SIZE)
                {
                    nBufferUnicode = LBUF_SIZE - 1;
                }
                d->output_prefix = alloc_lbuf("set_userstring");
                if (nullptr == d->output_prefix)
                {
                    clearstrings(d);
                    freeqs(d);
                    destroy_desc(d);
                    free_desc(d);
                    abort_restart_load();
                    return;
                }
                memcpy(d->output_prefix, pBufferUnicode, nBufferUnicode);
                d->output_prefix[nBufferUnicode] = '\0';
            }
            else
            {
                d->output_prefix = nullptr;
            }

            // Output Suffix
            //
            pBufferLatin1 = reinterpret_cast<char *>(getstring_noalloc(f, true, &nBufferLatin1));
            if ('\0' != pBufferLatin1[0])
            {
                pBufferUnicode = ConvertToUTF8(pBufferLatin1, &nBufferUnicode);
                if (nBufferUnicode >= LBUF_SIZE)
                {
                    nBufferUnicode = LBUF_SIZE - 1;
                }
                d->output_suffix = alloc_lbuf("set_userstring");
                if (nullptr == d->output_suffix)
                {
                    clearstrings(d);
                    freeqs(d);
                    destroy_desc(d);
                    free_desc(d);
                    abort_restart_load();
                    return;
                }
                memcpy(d->output_suffix, pBufferUnicode, nBufferUnicode);
                d->output_suffix[nBufferUnicode] = '\0';
            }
            else
            {
                d->output_suffix = nullptr;
            }

            // Host address.
            //
            pBufferLatin1 = reinterpret_cast<char *>(getstring_noalloc(f, true, &nBufferLatin1));
            pBufferUnicode = ConvertToUTF8(pBufferLatin1, &nBufferUnicode);
            if (nBufferUnicode >= sizeof(d->addr))
            {
                nBufferUnicode = sizeof(d->addr) - 1;
            }
            memcpy(d->addr, pBufferUnicode, nBufferUnicode);
            d->addr[nBufferUnicode] = '\0';

            // Doing.
            //
            pBufferLatin1 = reinterpret_cast<char *>(getstring_noalloc(f, true, &nBufferLatin1));
            pBufferUnicode = ConvertToUTF8(pBufferLatin1, &nBufferUnicode);
            if (nBufferUnicode >= sizeof(d->doing))
            {
                nBufferUnicode = sizeof(d->doing) - 1;
            }
            memcpy(d->doing, pBufferUnicode, nBufferUnicode);
            d->doing[nBufferUnicode] = '\0';

            // User name.
            //
            pBufferLatin1 = reinterpret_cast<char *>(getstring_noalloc(f, true, &nBufferLatin1));
            pBufferUnicode = ConvertToUTF8(pBufferLatin1, &nBufferUnicode);
            if (nBufferUnicode >= sizeof(d->username))
            {
                nBufferUnicode = sizeof(d->username) - 1;
            }
            memcpy(d->username, pBufferUnicode, nBufferUnicode);
            d->username[nBufferUnicode] = '\0';
        }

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
        d->quota = g_dc.cmd_quota_max;
        d->program_data = nullptr;
        d->connlog_id = 0;

        // The database can be older than restart.db after a crash.
        //
        bool bHavePlayer = true;
        if (!drv_Good_obj(d->player))
        {
            bHavePlayer = (0 == (d->flags & DS_CONNECTED));
            d->player = 0;
        }

        if (  !bHaveSockAddr
           || !bHavePlayer)
        {
            // #1141: fail closed, like the accept path (#1135).  A zeroed
            // sockaddr matches no rule in mux_subnet::compare_to, so every
            // later g_access_list query -- isForbid, the graduated site
            // thresholds, isRegistered -- and all same_source_key rate and
            // pre-auth accounting would silently fail open for the life of
            // this session.  Drop it rather than carry an unpoliceable one.
            //
            // Not damped like the accept-path refusal: this population is
            // bounded by who was connected across the restart and cannot be
            // driven by a remote flood, and each dropped session is worth a
            // line.
            STARTLOG(LOG_NET | LOG_SECURITY, "NET", "SITE");
            UTF8 *logBuf = alloc_mbuf("load_restart_db.LOG.noaddr");
            mux_sprintf(logBuf, MBUF_SIZE,
                T("[%d/%s] Restart session dropped: %s."),
                d->socket, d->addr[0] != '\0' ? d->addr : T("UNKNOWN"),
                bHaveSockAddr ? T("its player is not in the database")
                              : T("peer address unavailable"));
            g_pILog->log_text(logBuf);
            free_mbuf(logBuf);
            ENDLOG;

            // Never inserted into g_descriptors_list, so ganl_initialize()'s
            // adopt loop will not see this fd -- close it here or it leaks.
            if (INVALID_SOCKET != d->socket)
            {
                SOCKET_CLOSE(d->socket);
                d->socket = INVALID_SOCKET;
            }
            clearstrings(d);
            freeqs(d);
            destroy_desc(d);
            free_desc(d);
            continue;
        }

        auto it = g_descriptors_list.insert(g_descriptors_list.end(), d);
        g_descriptors_map.insert(make_pair(d, it));

        desc_addhash(d);
        if ((drv_Flags(d->player, FLAG_WORD1) & TYPE_MASK) == TYPE_PLAYER)
        {
            drv_s_Flags(d->player, FLAG_WORD2, drv_Flags(d->player, FLAG_WORD2) | CONNECTED);
        }
    }

    for (auto it = g_descriptors_list.begin(); it != g_descriptors_list.end(); )
    {
        d = *it;
	++it;
        if (  (d->flags & DS_CONNECTED)
           && !((drv_Flags(d->player, FLAG_WORD1) & TYPE_MASK) == TYPE_PLAYER))
        {
            shutdownsock(d, R_QUIT);
        }
    }

    mux_fclose(f);
    remove("restart.db");
    raw_broadcast(0, M_("GAME: Restart finished."));
}
#endif // HAVE_WORKING_FORK
