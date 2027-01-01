/*! \file attrcache.cpp
 * \brief Attribute caching module.
 *
 * The functions here manage the upper-level attribute value cache for
 * disk-based mode. It's not used in memory-based builds. The lower-level
 * storage is either CHashFile (.dir/.pag) or SQLite (.db).
 *
 * The upper-level cache is organized by an unordered_map and a linked list.
 * The former allows random access while the linked list helps find the
 * least-recently-used attribute.
 */

#include "copyright.h"
#include "autoconf.h"
#include "config.h"
#include "externs.h"
using namespace std;

#include "sqlite_backend.h"

CSQLiteBackend *g_pSQLiteBackend = nullptr;

static bool cache_initted = false;

// SQLite backend uses its own buffer for attribute retrieval.
//
static UTF8 sqlite_attr_buf[LBUF_SIZE];

static size_t cache_size = 0;
static uint64_t cache_hits = 0;
static uint64_t cache_misses = 0;

int cache_init(const UTF8 *indb)
{
    if (cache_initted)
    {
        return HF_OPEN_STATUS_ERROR;
    }

    g_pSQLiteBackend = new CSQLiteBackend();

    // Derive the SQLite database path from the input database name.
    // Shared with the bMinDB path in game.cpp, which could overflow (#1411).
    //
    char szPath[SIZEOF_PATHNAME];
    if (!derive_sqlite_path(szPath, sizeof(szPath), indb))
    {
        STARTLOG(LOG_ALWAYS, "INI", "LOAD");
        log_text(T("cache_init: input_database too long to derive a .sqlite path."));
        ENDLOG;
        delete g_pSQLiteBackend;
        g_pSQLiteBackend = nullptr;
        return HF_OPEN_STATUS_ERROR;
    }

    // Check if the database file exists before opening.
    // sqlite3_open creates the file if it doesn't exist.
    //
#if defined(WINDOWS_FILES)
    bool bNewDatabase = (_access(szPath, 0) != 0);
#else
    bool bNewDatabase = (access(szPath, F_OK) != 0);
#endif

    if (!g_pSQLiteBackend->Open(szPath))
    {
        delete g_pSQLiteBackend;
        g_pSQLiteBackend = nullptr;
        return HF_OPEN_STATUS_ERROR;
    }

    cache_initted = true;

    return bNewDatabase ? HF_OPEN_STATUS_NEW : HF_OPEN_STATUS_OLD;
}

void cache_close(void)
{
    if (g_pSQLiteBackend)
    {
        g_pSQLiteBackend->Close();
        delete g_pSQLiteBackend;
        g_pSQLiteBackend = nullptr;
    }
    cache_initted = false;
}

void cache_tick(void)
{
    if (g_pSQLiteBackend)
    {
        g_pSQLiteBackend->Tick();
    }
}

static void trim_attribute_cache(void)
{
    // Check to see if the cache needs to be trimmed.
    //
    while (cache_size > mudconf.max_cache_size)
    {
        if (mudstate.attribute_lru_cache_list.empty())
        {
            cache_size = 0;
            break;
        }

        // Blow the oldest thing away.
        //
        const auto it = mudstate.attribute_lru_cache_map.find(mudstate.attribute_lru_cache_list.front());
        cache_size -= it->second.data.size();
        mudstate.attribute_lru_cache_map.erase(it);
        mudstate.attribute_lru_cache_list.pop_front();
    }
}

const UTF8 *cache_get(Aname *nam, size_t *pLen, dbref *owner, int *flags)
{
    if (  nam == static_cast<Aname*>(nullptr)
       || !cache_initted)
    {
        *pLen = 0;
        *owner = NOTHING;
        *flags = 0;
        return nullptr;
    }

    if (!mudstate.bStandAlone)
    {
        // Check the cache, first.
        //
        const auto it = mudstate.attribute_lru_cache_map.find(*nam);
        if (it != mudstate.attribute_lru_cache_map.end())
        {
            // It was in the cache, so indicate this entry as the newest and return it.
            //
            cache_hits++;
            mudstate.attribute_lru_cache_list.splice(
                mudstate.attribute_lru_cache_list.end(),
                mudstate.attribute_lru_cache_list,
                it->second.lru_it
            );
        	*pLen = it->second.data.size();
            *owner = it->second.attr_owner;
            *flags = it->second.attr_flags;
            return it->second.data.data();
        }
        cache_misses++;
    }

    size_t nLength = 0;
    int db_owner = NOTHING;
    int db_flags = 0;
    if (g_pSQLiteBackend->Get(nam->object, nam->attrnum,
                              sqlite_attr_buf, sizeof(sqlite_attr_buf), &nLength,
                              &db_owner, &db_flags))
    {
        if (0 < nLength)
        {
            // Only a damaged database has a value without its terminator.
            //
            sqlite_attr_buf[nLength-1] = '\0';
        }
        *pLen = nLength;
        *owner = static_cast<dbref>(db_owner);
        *flags = db_flags;
        if (!mudstate.bStandAlone)
        {
            // Add this information to the cache.
            //
            statedata::AttrCacheEntry entry;
            entry.data.assign(sqlite_attr_buf, sqlite_attr_buf + nLength);
            entry.lru_it = mudstate.attribute_lru_cache_list.insert(
                mudstate.attribute_lru_cache_list.end(), *nam);
            entry.attr_owner = static_cast<dbref>(db_owner);
            entry.attr_flags = db_flags;
            cache_size += entry.data.size();
            mudstate.attribute_lru_cache_map.insert(make_pair(*nam, std::move(entry)));
            trim_attribute_cache();
        }
        return sqlite_attr_buf;
    }

    *pLen = 0;
    *owner = NOTHING;
    *flags = 0;
    return nullptr;
}


// cache_put no longer frees the pointer.
//
bool cache_put(Aname *nam, const UTF8 *value, size_t len, dbref owner, int flags)
{
    if (  !value
       || !nam
       || !cache_initted
       || len == 0)
    {
        return false;
    }
#if defined(HAVE_WORKING_FORK)
    if (mudstate.write_protect)
    {
        Log.tinyprintf(T("cache_put((%d,%d), \xE2\x80\x98%s\xE2\x80\x99, %u) while database is write-protected" ENDLINE),
            nam->object, nam->attrnum, value, len);
        return false;
    }
#endif // HAVE_WORKING_FORK

    if (len > LBUF_SIZE)
    {
        len = LBUF_SIZE;
    }

    // Write-through: write to SQLite immediately with separate owner/flags.
    //
    if (!g_pSQLiteBackend->Put(nam->object, nam->attrnum, value, len,
                               static_cast<int>(owner), flags))
    {
        Log.tinyprintf(T("cache_put((%d,%d), \xE2\x80\x98%s\xE2\x80\x99, %u) failed" ENDLINE),
            nam->object, nam->attrnum, value, len);
        return false;
    }

    if (!mudstate.bStandAlone)
    {
        // Update cache.
        //
        statedata::AttrCacheEntry entry;
        entry.data.assign(value, value + len);
        entry.lru_it = mudstate.attribute_lru_cache_list.insert(
            mudstate.attribute_lru_cache_list.end(), *nam);
        entry.attr_owner = owner;
        entry.attr_flags = flags;

        const auto it = mudstate.attribute_lru_cache_map.find(*nam);
        if (it != mudstate.attribute_lru_cache_map.end())
        {
            // It was in the cache map, so replace and delete the old list entry.
            //
            cache_size += entry.data.size() - it->second.data.size();
            mudstate.attribute_lru_cache_list.erase(it->second.lru_it);
            it->second = std::move(entry);
        }
        else
        {
            // It wasn't in the cache map, so create a mapping.
            //
            cache_size += entry.data.size();
            mudstate.attribute_lru_cache_map.insert(make_pair(*nam, std::move(entry)));
        }
        trim_attribute_cache();
    }
    return true;
}

bool cache_sync(void)
{
    if (g_pSQLiteBackend)
    {
        g_pSQLiteBackend->Sync();
    }
    return true;
}

// Delete this attribute from the database.
//
bool cache_del(Aname *nam)
{
    if (  !nam
       || !cache_initted)
    {
        return false;
    }

#if defined(HAVE_WORKING_FORK)
    if (mudstate.write_protect)
    {
        Log.tinyprintf(T("cache_del((%d,%d)) while database is write-protected" ENDLINE),
            nam->object, nam->attrnum);
        return false;
    }
#endif // HAVE_WORKING_FORK

    if (!g_pSQLiteBackend->Del(nam->object, nam->attrnum))
    {
        Log.tinyprintf(T("cache_del((%d,%d)) failed" ENDLINE),
            nam->object, nam->attrnum);
        return false;
    }

    if (!mudstate.bStandAlone)
    {
        // Update cache.
        //
        const auto it = mudstate.attribute_lru_cache_map.find(*nam);
        if (it != mudstate.attribute_lru_cache_map.end())
        {
            // It was in the cache, so delete it.
            //
            cache_size -= it->second.data.size();
            mudstate.attribute_lru_cache_list.erase(it->second.lru_it);
            mudstate.attribute_lru_cache_map.erase(it);
        }
    }
    return true;
}

// Preload built-in attributes (attrnum < 256) for an object into the LRU
// cache in a single bulk read from SQLite.  This avoids individual cache
// misses when the game first touches a freshly-connected player or a room
// the player moves into.
//
void cache_preload(dbref obj)
{
    if (  !cache_initted
       || mudstate.bStandAlone)
    {
        return;
    }

    if (!g_pSQLiteBackend->GetBuiltin(
        static_cast<unsigned int>(obj),
        [obj](unsigned int attrnum, const UTF8 *value, size_t len,
              int db_owner, int db_flags)
        {
            Aname nam;
            nam.object = static_cast<unsigned int>(obj);
            nam.attrnum = attrnum;

            // Skip if already in cache.
            //
            if (mudstate.attribute_lru_cache_map.find(nam)
                != mudstate.attribute_lru_cache_map.end())
            {
                return;
            }

            statedata::AttrCacheEntry entry;
            entry.data.assign(value, value + len);
            if (!entry.data.empty())
            {
                // Only a damaged database has a value without its terminator.
                //
                entry.data.back() = '\0';
            }
            entry.lru_it = mudstate.attribute_lru_cache_list.insert(
                mudstate.attribute_lru_cache_list.end(), nam);
            entry.attr_owner = static_cast<dbref>(db_owner);
            entry.attr_flags = db_flags;
            cache_size += entry.data.size();
            mudstate.attribute_lru_cache_map.insert(
                std::make_pair(nam, std::move(entry)));
        }))
    {
        Log.tinyprintf(T("cache_preload: failed bulk preload for #%d" ENDLINE), obj);
    }

    trim_attribute_cache();
}

void list_cache_stats(dbref player)
{
    size_t nEntries = mudstate.attribute_lru_cache_map.size();
    uint64_t total = cache_hits + cache_misses;

    // mux_vsnprintf() has no floating point, and stops the server if asked.
    //
    const unsigned long hit_permille = (total > 0)
        ? static_cast<unsigned long>((1000 * cache_hits + total / 2) / total) : 0;

    notify(player, T("--- Attribute Cache ---"));
    notify(player, tprintf(T("Entries: %lu   Size: %lu bytes   Max: %d bytes"),
        static_cast<unsigned long>(nEntries),
        static_cast<unsigned long>(cache_size),
        mudconf.max_cache_size));
    notify(player, tprintf(T("Hits: %llu   Misses: %llu   Hit rate: %lu.%lu%%"),
        static_cast<unsigned long long>(cache_hits),
        static_cast<unsigned long long>(cache_misses),
        hit_permille / 10, hit_permille % 10));

    CSQLiteDB::Stats st = g_pSQLiteBackend->GetDB().GetStats();

    notify(player, T("--- SQLite Storage ---"));
    notify(player, tprintf(T("Attr gets: %llu   puts: %llu   dels: %llu   bulk loads: %llu"),
        static_cast<unsigned long long>(st.attr_gets),
        static_cast<unsigned long long>(st.attr_puts),
        static_cast<unsigned long long>(st.attr_dels),
        static_cast<unsigned long long>(st.attr_bulk_loads)));
    notify(player, tprintf(T("Obj inserts: %llu   updates: %llu   loads: %llu"),
        static_cast<unsigned long long>(st.obj_inserts),
        static_cast<unsigned long long>(st.obj_updates),
        static_cast<unsigned long long>(st.obj_loads)));
}
