/*! \file mail_mod.h
 * \brief Mail Module — @mail system as a loadable module
 *
 * This module implements the MUX @mail system as a dynamically loaded
 * module rather than compiled into the netmux binary.
 */

#ifndef MAIL_MOD_H
#define MAIL_MOD_H

#include <atomic>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "timeutil.h"

#ifndef NOTHING
#define NOTHING (-1)
#endif

const MUX_CID CID_MailMod = UINT64_C(0x00000002D7A3E1B5);

// #1875: soft caps for @malias growth (process memory + SQLite rewrite cost).
// Enforced on create/add and when loading persisted aliases.
//
#define MAX_MALIAS_PER_OWNER   50
#define MAX_MALIAS_MEMBERS     100

// Composition attributes (mirrored from attrs.h).  These carry AF_INTERNAL
// and/or AF_DARK, so mux_IAttributeAccess Set/Get with the player as
// executor always fails permission checks.  Use IObjectInfo::AtrAddRaw /
// AtrGet / AtrClr instead (#1229).
//
#define MOD_A_MAILTO      205
#define MOD_A_MAILMSG     206
#define MOD_A_MAILSUB     207
#define MOD_A_MAILFLAGS   211
#define MOD_A_MAILCURF    208
#define MOD_A_MAILFOLDERS 96

// Room for a name with colors.
//
#define MOD_NAME_SIZE     512

// Mail message flags (mirrored from mail.h).
//
#define M_ISREAD    0x0001
#define M_UNREAD    0x0FFE
#define M_CLEARED   0x0002
#define M_URGENT    0x0004
#define M_MASS      0x0008
#define M_SAFE      0x0010
#define M_TAG       0x0040
#define M_FORWARD   0x0080
#define M_FMASK     0xF0FF
#define M_ALL       0x1000
#define M_MSUNREAD  0x2000
#define M_REPLY     0x4000

#define MAX_FOLDERS 15
#define FOLDER_NAME_LEN 20
#define All(ms)     ((ms).flags & M_ALL)
#define FolderBit(f) (256 * (f))
#define Folder(m)   ((m->read & ~M_FMASK) >> 8)
#define Read(m)     (m->read & M_ISREAD)
#define Cleared(m)  (m->read & M_CLEARED)
#define Unread(m)   (!Read(m))
#define Urgent(m)   (m->read & M_URGENT)
#define Mass(m)     (m->read & M_MASS)
#define M_Safe(m)   (m->read & M_SAFE)
#define Forward(m)  (m->read & M_FORWARD)
#define Tagged(m)   (m->read & M_TAG)

// @mail command switch keys (mirrored from externs.h).
//
#define MAIL_STATS      1
#define MAIL_DSTATS     2
#define MAIL_FSTATS     3
#define MAIL_DEBUG      4
#define MAIL_NUKE       5
#define MAIL_FOLDER     6
#define MAIL_LIST       7
#define MAIL_READ       8
#define MAIL_CLEAR      9
#define MAIL_UNCLEAR    10
#define MAIL_PURGE      11
#define MAIL_FILE       12
#define MAIL_TAG        13
#define MAIL_UNTAG      14
#define MAIL_FORWARD    15
#define MAIL_SEND       16
#define MAIL_EDIT       17
#define MAIL_URGENT     18
#define MAIL_ALIAS      19
#define MAIL_ALIST      20
#define MAIL_PROOF      21
#define MAIL_ABORT      22
#define MAIL_QUICK      23
#define MAIL_REVIEW     24
#define MAIL_RETRACT    25
#define MAIL_CC         26
#define MAIL_SAFE       27
#define MAIL_REPLY      28
#define MAIL_REPLYALL   29
#define MAIL_BCC        30
#define MAIL_NEXT       31
#define MAIL_UNSAFE     32
#define MAIL_QUOTE      0x100

// @malias switch keys.
//
#define MALIAS_DESC     1
#define MALIAS_CHOWN    2
#define MALIAS_ADD      3
#define MALIAS_REMOVE   4
#define MALIAS_DELETE   5
#define MALIAS_RENAME   6
#define MALIAS_LIST     8
#define MALIAS_STATUS   9

// Folder switch keys.
//
#define FOLDER_SET      1
#define FOLDER_READ     2
#define FOLDER_FILE     4
#define FOLDER_LIST     8

// Mail message structure.
//
struct mail
{
    dbref        to;
    dbref        from;
    int          number;
    std::string  time;
    std::string  subject;
    std::string  tolist;
    int          read;
    int64_t      sqlite_id;

    mail() : to(NOTHING), from(NOTHING), number(0),
        read(0), sqlite_id(0) {}
};

// Message body storage (reference-counted deduplication).
//
struct mail_body
{
    std::string m_pMessage;
    int         m_nRefs;

    mail_body() : m_nRefs(0) {}
};

// Mail alias.
//
#define GMA_NOTFOUND    1
#define GMA_FOUND       2
#define GMA_INVALIDFORM 3

#define SIZEOF_MALIAS   64

struct malias_t
{
    int   owner;
    std::string name;
    std::string desc;
    size_t desc_width;
    std::vector<dbref> list;

    malias_t() : owner(NOTHING), desc_width(0) {}
};

// Mail selector for list/read operations.
//
typedef unsigned int mail_flag;

struct mail_selector
{
    // Message index / age filters: full-width integers (#1402).
    //
    int64_t   low;
    int64_t   high;
    mail_flag flags;
    dbref     player;
    int64_t   days;
    int       day_comp;
};

class CMailMod : public mux_IMailControl, mux_IServerEventsSink
{
private:
    mux_ILog                  *m_pILog;
    mux_IServerEventsControl  *m_pIServerEventsControl;
    mux_INotify               *m_pINotify;
    mux_IObjectInfo           *m_pIObjectInfo;
    mux_IAttributeAccess      *m_pIAttributeAccess;
    mux_IPermissions          *m_pIPermissions;
    // Game-policy config (#1654).  May be nullptr against an older engine;
    // consumers default to not charging.
    mux_IGameConfig           *m_pIGameConfig;
    mux_IMailDelivery         *m_pIMailDelivery;

    // Storage interface — provided by the engine via Initialize().
    //
    mux_IMailStorage *m_pIStorage;

    // Configuration (passed via Initialize).
    //
    int m_mail_expiration;
    int m_mail_per_player;

    // Mail data — owned by the module.
    //
    std::unordered_map<dbref, std::list<mail>> m_mail_htab;
    std::vector<mail_body> m_mail_list;

    // Alias data.
    //
    std::vector<std::unique_ptr<malias_t>> m_malias;

    // Softcode gen-sync (#1191): bumped on every write-through mutation.
    //
    int m_revision;

    // Internal helpers.
    //
    void bump_revision(void);
    bool LoadMailBodies(void);
    bool LoadMailHeaders(void);
    bool LoadMailAliases(void);
    void ClearRuntimeData(void);

    // Composition attr helpers — raw attr access for AF_INTERNAL mail state.
    //
    bool set_comp_attr(dbref player, int attrnum, const UTF8 *value);
    bool get_comp_attr(dbref player, int attrnum, UTF8 *buf, size_t nBuf);
    bool clr_comp_attr(dbref player, int attrnum);

    // Selector and matching helpers.
    //
    bool parse_msglist(const UTF8 *msglist, struct mail_selector *ms,
        dbref player);
    bool mail_match(struct mail *mp, struct mail_selector &ms, int num);
    int  player_folder(dbref player);
    void set_player_folder(dbref player, int fnum);
    // Attribute write that reports a refusal instead of discarding it
    // (#1620).  All four Mailcurf/Mailfolders writes go through this.

    const UTF8 *get_folder_name(dbref player, int fld);
    int  get_folder_number(dbref player, const UTF8 *name);
    int  parse_folder(dbref player, const UTF8 *folder_string);
    std::vector<std::pair<int, std::string>> get_folders(dbref player);
    void add_folder_name(dbref player, int fld, const UTF8 *name);
    bool mail_to_player(dbref player, struct mail *mp);
    bool mail_from_player(dbref player, struct mail *mp);
    void count_mail_internal(dbref player, int folder,
        int *rcount, int *ucount, int *ccount);
    void urgent_mail_internal(dbref player, int folder, int *ucount);

    // Display helpers.
    //
    static UTF8 *status_chars(struct mail *mp);
    UTF8 *mail_list_time(const UTF8 *the_time);
    void get_player_name(dbref who, UTF8 *buf, size_t bufsize);
    dbref find_player(dbref player, const UTF8 *pName);
    bool is_connected_visible(dbref who, dbref viewer);

    // Command implementations.
    //
    void do_mail_flags(dbref player, const UTF8 *msglist,
        mail_flag flag, bool negate);
    void do_mail_purge(dbref player);
    void do_mail_list(dbref player, const UTF8 *arg1,
        const UTF8 *arg2, bool sub);
    void do_mail_debug(dbref player, const UTF8 *action, const UTF8 *victim);
    void do_mail_read(dbref player, const UTF8 *arg1,
        const UTF8 *arg2);
    void do_mail_next(dbref player);
    void do_mail_file(dbref player, const UTF8 *msglist,
        const UTF8 *folder);
    void do_mail_stats(dbref player, const UTF8 *name, int full);
    bool do_mail_stub(dbref player, const UTF8 *arg1,
        const UTF8 *arg2);
    void do_mail_change_folder(dbref player, const UTF8 *fld,
        const UTF8 *newname);
    void DoListMailBrief(dbref player);
    void ListMailInFolder(dbref player, const UTF8 *folder_name,
        const UTF8 *msglist);
    void ListMailInFolderNumber(dbref player, int folder_num,
        const UTF8 *msglist);
    void do_mail_review(dbref player, const UTF8 *name,
        const UTF8 *msglist);
    void do_mail_review_all(dbref player, const UTF8 *msglist);
    void do_mail_retract(dbref player, const UTF8 *name,
        const UTF8 *msglist);
    void do_mail_nuke(dbref player);

    // Delivery pipeline.
    //
    void send_mail(dbref player, dbref target, const UTF8 *tolist,
        const UTF8 *subject, int number, mail_flag flags, bool silent);
    void mail_to_list(dbref player, UTF8 *list, const UTF8 *subject,
        const UTF8 *message, mail_flag flags, bool silent);
    std::string make_numlist(dbref player, const UTF8 *arg, bool bBlind);
    std::string make_namelist(dbref player, const UTF8 *arg);
    struct mail *mail_fetch(dbref player, int num);
    int  add_mail_message(dbref player, const UTF8 *message);

    // Composition commands.
    //
    void do_expmail_start(dbref player, const UTF8 *arg,
        const UTF8 *subject);
    void do_expmail_stop(dbref player, int flags);
    void do_expmail_abort(dbref player);
    void do_mail_quick(dbref player, const UTF8 *arg1,
        const UTF8 *arg2);
    void do_mail_cc(dbref player, const UTF8 *arg, bool bBlind);
    void do_mail_fwd(dbref player, const UTF8 *msg,
        const UTF8 *tolist);
    void do_mail_reply(dbref player, const UTF8 *msg, bool all,
        int key);
    void do_mail_proof(dbref player);
    void do_edit_msg(dbref player, const UTF8 *from, const UTF8 *to);

    // Malias helpers.
    //
    malias_t *get_malias(dbref player, const UTF8 *alias, int *pnResult);
    bool is_exp_mail(dbref player);
    bool make_canonical_alias(const UTF8 *alias, UTF8 *buf,
        size_t bufsize, size_t *pnLen);

    // Malias command implementations.
    //
    void do_malias_switch(dbref player, const UTF8 *a1, const UTF8 *a2);
    void do_malias_create(dbref player, const UTF8 *alias, const UTF8 *tolist);
    void do_malias_list(dbref player, const UTF8 *alias);
    void do_malias_list_all(dbref player);
    void do_malias_adminlist(dbref player);
    void do_malias_desc(dbref player, const UTF8 *alias, const UTF8 *desc);
    void do_malias_chown(dbref player, const UTF8 *alias, const UTF8 *owner);
    void do_malias_add(dbref player, const UTF8 *alias, const UTF8 *person);
    void do_malias_remove(dbref player, const UTF8 *alias, const UTF8 *person);
    void do_malias_rename(dbref player, const UTF8 *alias, const UTF8 *newname);
    void do_malias_delete(dbref player, const UTF8 *alias);
    void do_malias_status(dbref player);

    // Message body management.
    //
    void mail_db_grow(int newtop);
    int  new_mail_message(const UTF8 *message, int number);
    const UTF8 *MessageFetch(int number);
    size_t MessageFetchSize(int number);
    void MessageReferenceInc(int number);
    void MessageReferenceDec(int number);

    // Mail list management.
    //
    std::list<mail> *MailList(dbref player);
    void MailListRemoveAll(dbref player);

    // SQLite write-through.
    //
    // #1630: every write below can be refused -- foreign keys, constraint
    // violations, a closed database, a full disk -- and discarding the
    // result lets stored state diverge from memory with nothing to notice.
    // That is #1587's shape exactly: a delete refused by a foreign key,
    // silently, for long enough that the symptom took a full investigation.
    // Checking cannot make a refused write land; it converts an invisible
    // divergence into a log grep.
    //
    void log_storage_failure(MUX_RESULT mr, const char *fmt, ...)
#if defined(__GNUC__)
        __attribute__((format(printf, 3, 4)))
#endif
        ;

    void sqlite_wt_insert_mail(struct mail *mp);
    void sqlite_wt_update_mail_flags(struct mail *mp);
    void sqlite_wt_delete_mail(struct mail *mp);
    void sqlite_wt_delete_all_mail(int to_player);
    void sqlite_wt_mail_body(int number, const UTF8 *message);
    void sqlite_wt_delete_mail_body(int number);
    void sqlite_wt_sync_all_aliases(void);
    bool save_aliases(void);

public:
    // mux_IUnknown
    //
    MUX_RESULT QueryInterface(MUX_IID iid, void **ppv) override;
    uint32_t   AddRef(void) override;
    uint32_t   Release(void) override;

    // mux_IMailControl
    //
    MUX_RESULT Initialize(mux_IMailStorage *pStorage,
        int mail_expiration, int mail_per_player) override;
    MUX_RESULT PlayerConnect(dbref player) override;
    MUX_RESULT PlayerNuke(dbref player) override;
    MUX_RESULT MailCommand(dbref executor, int key,
        const UTF8 *pArg1, const UTF8 *pArg2) override;
    MUX_RESULT MaliasCommand(dbref executor, int key,
        const UTF8 *pArg1, const UTF8 *pArg2) override;
    MUX_RESULT FolderCommand(dbref executor, int key, int nargs,
        const UTF8 *pArg1, const UTF8 *pArg2) override;
    MUX_RESULT CheckMail(dbref player, int folder, bool silent) override;
    MUX_RESULT ExpireMail(void) override;
    MUX_RESULT CountMail(dbref player, int folder,
        int *pRead, int *pUnread, int *pCleared) override;
    MUX_RESULT DestroyPlayerMail(dbref player) override;
    MUX_RESULT GetRevision(int *pRev) override;
    MUX_RESULT SaveAll(void) override;
    MUX_RESULT SoftcodeSend(dbref player, const UTF8 *recipients,
        const UTF8 *subject, const UTF8 *message, const UTF8 **ppError) override;

    // mux_IServerEventsSink
    //
    void startup(void) override;
    void presync_database(void) override;
    void presync_database_sigsegv(void) override;
    void dump_database(int dump_type) override;
    void dump_complete_signal(void) override;
    void shutdown(void) override;
    void dbck(void) override;
    void connect(dbref player, int isnew, int num) override;
    void disconnect(dbref player, int num) override;
    void data_create(dbref object) override;
    void data_clone(dbref clone, dbref source) override;
    void data_free(dbref object) override;

    CMailMod(void);
    MUX_RESULT FinalConstruct(void);
    virtual ~CMailMod();

private:
    std::atomic<uint32_t> m_cRef;
    bool m_bLoading;  // Suppress write-through during bulk load.
};

class CMailModFactory : public mux_IClassFactory
{
public:
    MUX_RESULT QueryInterface(MUX_IID iid, void **ppv) override;
    uint32_t   AddRef(void) override;
    uint32_t   Release(void) override;

    MUX_RESULT CreateInstance(mux_IUnknown *pUnknownOuter, MUX_IID iid,
        void **ppv) override;
    MUX_RESULT LockServer(bool bLock) override;

    CMailModFactory(void);
    virtual ~CMailModFactory();

private:
    std::atomic<uint32_t> m_cRef;
};

#endif // MAIL_MOD_H
