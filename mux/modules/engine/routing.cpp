/*! \file routing.cpp
 * \brief Routing: the shortest way between rooms marked NAVIGABLE.
 *
 * All navigable rooms and the exits between them form one graph.  It is built
 * when somebody asks for a route, and dropped when a room or an exit changes.
 *
 * For each destination that somebody asked for, it remembers the next exit
 * from every room.  A table of all pairs would take gigabytes for a large map.
 *
 * See docs/design-routing.md for the original design.
 */

#include "copyright.h"
#include "autoconf.h"
#include "config.h"
#include "externs.h"

#include "attrs.h"
#include "command.h"
#include "flags.h"
#include "routing.h"

#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <queue>

// ---------------------------------------------------------------------------
// The graph.  Rooms have dense indexes.
// ---------------------------------------------------------------------------

struct ExitEdge
{
    dbref exit_dbref;
    int   dest_idx;
};

// The next exit toward one destination, by index of the room.  NOTHING where
// there is no route.
//
typedef std::vector<dbref> RouteRow;

// The most entries that all rows may have together.
//
static const size_t ROUTE_MAX_CACHED = 4*1024*1024;

static bool                                 g_built = false;
static std::unordered_map<dbref, int>       g_node_index;   // room -> index.
static std::vector<dbref>                   g_rooms;        // index -> room.
static std::vector<std::vector<ExitEdge>>   g_adj;          // exits of a room.
static std::vector<std::vector<int>>        g_sources;      // rooms with an exit to it.
static std::unordered_map<int, RouteRow>    g_rows;         // by destination.

void route_invalidate(void)
{
    if (g_built)
    {
        g_built = false;
        g_node_index.clear();
        g_rooms.clear();
        g_adj.clear();
        g_sources.clear();
        g_rows.clear();
    }
}

void route_init(void)
{
    route_invalidate();
}

void route_shutdown(void)
{
    route_invalidate();
}

// ---------------------------------------------------------------------------
// Collect the exits of a single room (walks parent chain).
// ---------------------------------------------------------------------------

static void collect_room_edges(dbref room, std::vector<ExitEdge> &edges)
{
    std::unordered_set<dbref> seen_exits;
    int level;
    dbref parent;
    ITER_PARENTS(room, parent, level)
    {
        dbref exit_obj;
        DOLIST(exit_obj, Exits(parent))
        {
            if (  !isExit(exit_obj)
               || !seen_exits.insert(exit_obj).second)
            {
                continue;
            }

            const UTF8 *vdest = atr_get_raw(exit_obj, A_EXITVARDEST);
            if (vdest && *vdest)
            {
                continue;
            }

            // The destination must be navigable, too.
            //
            auto it = g_node_index.find(Location(exit_obj));
            if (it != g_node_index.end())
            {
                edges.push_back({exit_obj, it->second});
            }
        }
    }
}

static void route_build(void)
{
    if (g_built)
    {
        return;
    }
    g_built = true;

    dbref thing;
    DO_WHOLE_DB(thing)
    {
        if (  isRoom(thing)
           && !isGarbage(thing)
           && Navigable(thing))
        {
            g_node_index[thing] = static_cast<int>(g_rooms.size());
            g_rooms.push_back(thing);
        }
    }

    const size_t n = g_rooms.size();
    g_adj.resize(n);
    g_sources.resize(n);
    for (size_t i = 0; i < n; i++)
    {
        collect_room_edges(g_rooms[i], g_adj[i]);
        for (const auto &edge : g_adj[i])
        {
            g_sources[edge.dest_idx].push_back(static_cast<int>(i));
        }
    }
}

// ---------------------------------------------------------------------------
// Find the next exit toward one destination from every room.
// ---------------------------------------------------------------------------

static const RouteRow &route_row(int dest_idx)
{
    auto it = g_rows.find(dest_idx);
    if (it != g_rows.end())
    {
        return it->second;
    }

    const size_t n = g_rooms.size();
    if (ROUTE_MAX_CACHED < (g_rows.size() + 1) * n)
    {
        g_rows.clear();
    }

    // How far is each room from the destination?
    //
    std::vector<int> dist(n, -1);
    std::queue<int> queue;
    dist[dest_idx] = 0;
    queue.push(dest_idx);
    while (!queue.empty())
    {
        const int cur = queue.front();
        queue.pop();
        for (int src : g_sources[cur])
        {
            if (dist[src] < 0)
            {
                dist[src] = dist[cur] + 1;
                queue.push(src);
            }
        }
    }

    // Take the first exit which leads one step closer.
    //
    RouteRow row(n, NOTHING);
    for (size_t i = 0; i < n; i++)
    {
        if (dist[i] <= 0)
        {
            continue;
        }
        for (const auto &edge : g_adj[i])
        {
            if (dist[edge.dest_idx] == dist[i] - 1)
            {
                row[i] = edge.exit_dbref;
                break;
            }
        }
    }
    return g_rows.emplace(dest_idx, std::move(row)).first->second;
}

// ---------------------------------------------------------------------------
// The exits from source to destination, or only the first one.  Both rooms are
// in the graph.
// ---------------------------------------------------------------------------

static void route_get_path(dbref source, dbref destination,
                           std::vector<dbref> &path, bool whole)
{
    int cur = g_node_index[source];
    const int dest = g_node_index[destination];
    const RouteRow &row = route_row(dest);

    // Each exit leads one step closer.
    //
    while (cur != dest && NOTHING != row[cur])
    {
        path.push_back(row[cur]);
        if (!whole)
        {
            return;
        }
        cur = g_node_index[Location(row[cur])];
    }
}

// ---------------------------------------------------------------------------
// Query interface.
// ---------------------------------------------------------------------------

void route_query(dbref executor, dbref source, dbref destination,
                 int options, UTF8 *buff, UTF8 **bufc)
{
    // Handle rebuild option (wizard-only).
    //
    if (options & ROUTE_OPT_REBUILD)
    {
        if (!Wizard(executor))
        {
            safe_str(S_("#-1 PERMISSION DENIED"), buff, bufc);
            return;
        }
        route_invalidate();
    }

    // Validate source and destination.
    //
    if (  !Good_obj(source)
       || !isRoom(source)
       || !Good_obj(destination)
       || !isRoom(destination))
    {
        safe_str(S_("#-2"), buff, bufc);
        return;
    }

    // Same room?
    //
    if (source == destination)
    {
        if (options & ROUTE_OPT_DISTANCE)
        {
            safe_chr('0', buff, bufc);
        }
        else if (options & ROUTE_OPT_PATH)
        {
            // Empty path -- already there.
        }
        else
        {
            safe_str(S_("#-1"), buff, bufc);
        }
        return;
    }

    // Ensure navigable rooms are scanned.
    //
    route_build();

    // Check that both rooms are navigable.
    //
    if (  g_node_index.find(source) == g_node_index.end()
       || g_node_index.find(destination) == g_node_index.end())
    {
        safe_str(S_("#-1 NOT NAVIGABLE"), buff, bufc);
        return;
    }

    std::vector<dbref> path;
    route_get_path(source, destination, path,
        0 != (options & (ROUTE_OPT_PATH | ROUTE_OPT_DISTANCE)));
    if (path.empty())
    {
        safe_str(S_("#-1 NO ROUTE"), buff, bufc);
        return;
    }

    // Locked mode validates only the next hop at query time.
    //
    if (  (options & ROUTE_OPT_LOCKED)
       && !could_doit(executor, path[0], A_LOCK))
    {
        safe_str(S_("#-1 EXIT IMPASSABLE"), buff, bufc);
        return;
    }

    if (options & ROUTE_OPT_PATH)
    {
        for (size_t i = 0; i < path.size(); i++)
        {
            if (i > 0)
            {
                safe_chr(' ', buff, bufc);
            }
            safe_tprintf_str(buff, bufc, T("#%d"), path[i]);
        }
        return;
    }

    if (options & ROUTE_OPT_DISTANCE)
    {
        safe_ltoa(static_cast<long>(path.size()), buff, bufc);
        return;
    }

    // Default: return next-hop exit.
    //
    safe_tprintf_str(buff, bufc, T("#%d"), path[0]);
}

// ---------------------------------------------------------------------------
// C-level next-hop lookup for @walk/@patrol.
// ---------------------------------------------------------------------------

dbref route_next_exit(dbref executor, dbref source, dbref destination,
                      int options)
{
    if (  !Good_obj(source)
       || !isRoom(source)
       || !Good_obj(destination)
       || !isRoom(destination)
       || source == destination)
    {
        return NOTHING;
    }

    route_build();

    if (  g_node_index.find(source) == g_node_index.end()
       || g_node_index.find(destination) == g_node_index.end())
    {
        return NOTHING;
    }

    std::vector<dbref> path;
    route_get_path(source, destination, path, false);
    dbref next_exit = path.empty() ? NOTHING : path[0];

    if (  next_exit != NOTHING
       && (options & ROUTE_OPT_LOCKED)
       && !could_doit(executor, next_exit, A_LOCK))
    {
        return NOTHING;
    }

    return next_exit;
}
