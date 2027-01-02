/*! \file attrcache.h
 * \brief Attribute caching module.
 *
 */

#ifndef ATTRCACHE_H
#define ATTRCACHE_H

typedef struct Aname
{
    unsigned int    object;
    unsigned int    attrnum;

    bool operator==(const Aname a) const
    {
        return this->object == a.object
            && this->attrnum == a.attrnum;
    }
} Aname;

const UTF8 *cache_get(Aname *nam, size_t *pLen, dbref *owner, int *flags);
bool cache_put(Aname *nam, const UTF8 *obj, size_t len, dbref owner, int flags);
int cache_init(const UTF8 *indb);
void cache_close(void);
void cache_tick(void);
bool cache_sync(void);
bool cache_flush_writes(void);
bool cache_flush_failed(void);
void cache_discard_writes(void);
// Drop pending OP_CODE_CACHE_PUT ops only (keep attribute put/del).
// Used by jitstats(flush) so a subsequent DELETE FROM code_cache is not
// undone by a later write-queue flush re-inserting the same programs (#1316).
//
void cache_discard_code_cache_writes(void);
void cache_collect_pending_attrnums(dbref thing, std::vector<int> &attrnums);

// Per-object attribute-number list, as SQLite sees it (#2077).  Caches only
// the storage half; callers must still apply cache_collect_pending_attrnums
// on top, because the pending overlay changes as the write queue drains.
bool cache_lookup_attrnum_list(dbref thing, std::vector<int> &attrnums);
void cache_store_attrnum_list(dbref thing, const std::vector<int> &attrnums);
void cache_invalidate_attrnum_list(dbref thing);
void cache_queue_code_cache_put(
    const char *source_hash, int source_hash_len,
    const char *blob_hash, int blob_hash_len,
    const void *memory_blob, int memory_len,
    const void *code_blob, int code_len,
    int64_t entry_pc, int64_t code_size,
    const void *str_blob, int str_len, int64_t str_pool_end,
    const void *fargs_blob, int fargs_len, int64_t fargs_pool_end,
    int64_t out_pool_end,
    int64_t out_addr, int needs_jit,
    int folds, int ecalls, int tier2_calls, int native_ops,
    int64_t max_func_depth,
    int64_t n_func_calls,
    const void *deps_blob, int deps_len);
bool cache_del(Aname *nam);
void cache_preload(dbref obj);
void cache_preload_obj(dbref obj, bool bAll);
void cache_preload_nearby(dbref obj, int depth);
void cache_preload_deferred_bfs(dbref room, int depth);
int cache_count(dbref obj);
void list_cache_stats(dbref player);

struct CacheStats
{
    uint64_t hits;
    uint64_t misses;
    size_t   entries;
    size_t   size;
};
void cache_get_stats(CacheStats *pStats);

#endif // !ATTRCACHE_H
