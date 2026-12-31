// t6h4.cpp -- Read the flatfile of TinyMUSH 4.
//
// TinyMUSH 4 (4.0.0.1072 and later) writes a flatfile with named fields, flags,
// powers and attributes.  It is described in docs/Code/FLATFILE_FORMAT.md of
// https://github.com/TinyMUSH/TinyMUSH.
//
//   +TINYMUSH-DATABASE 1
//   charset utf-8
//   +ATTRIBUTES
//   attribute 256 "NOTE" visual
//   +OBJECTS
//   object 0
//   type room
//   name "Limbo"
//   &Desc "Text"
//   &NOTE owner=5 flags=no_inherit "Text"
//   end
//   +END <size> <crc32>
//
// It is loaded in the T6H_GAME of the older flatfiles, as a TinyMUSH 3.2 game,
// so that every conversion applies.  What TinyMUSH 3.2 does not have is left
// out, and counted in a warning.
//
#include "omega.h"
#include "t6hgame.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <time.h>
#include <map>
#include <set>
#include <string>

#define T6H4_MAGIC   "+TINYMUSH-DATABASE "
#define T6H4_VERSION "1"

struct T6H4_NAME
{
    const char *pName;
    int         iWord;
    unsigned    mask;
};

static const T6H4_NAME t6h4_flags[] =
{
    { "ABODE",             2, T6H_ABODE },
    { "BLIND",             2, T6H_BLIND },
    { "CHOWN_OK",          1, T6H_CHOWN_OK },
    { "DARK",              1, T6H_DARK },
    { "FREE",              3, T6H_NODEFAULT },
    { "GOING",             1, T6H_GOING },
    { "HAVEN",             1, T6H_HAVEN },
    { "INHERIT",           1, T6H_INHERIT },
    { "JUMP_OK",           1, T6H_JUMP_OK },
    { "KEY",               2, T6H_KEY },
    { "LINK_OK",           1, T6H_LINK_OK },
    { "MONITOR",           1, T6H_MONITOR },
    { "NOSPOOF",           1, T6H_NOSPOOF },
    { "OPAQUE",            1, T6H_OPAQUE },
    { "QUIET",             1, T6H_QUIET },
    { "STICKY",            1, T6H_STICKY },
    { "TRACE",             1, T6H_TRACE },
    { "UNFINDABLE",        2, T6H_UNFINDABLE },
    { "VISUAL",            1, T6H_VISUAL },
    { "WIZARD",            1, T6H_WIZARD },
    { "ANSI",              2, T6H_ANSI },
    { "PARENT_OK",         2, T6H_PARENT_OK },
    { "ROYALTY",           1, T6H_ROYALTY },
    { "AUDIBLE",           1, T6H_HEARTHRU },
    { "BOUNCE",            2, T6H_BOUNCE },
    { "CONNECTED",         2, T6H_CONNECTED },
    { "DESTROY_OK",        1, T6H_DESTROY_OK },
    { "ENTER_OK",          1, T6H_ENTER_OK },
    { "FIXED",             2, T6H_FIXED },
    { "UNINSPECTED",       2, T6H_UNINSPECTED },
    { "HALTED",            1, T6H_HALT },
    { "IMMORTAL",          1, T6H_IMMORTAL },
    { "GAGGED",            2, T6H_GAGGED },
    { "CONSTANT",          2, T6H_CONSTANT_ATTRS },
    { "LIGHT",             2, T6H_LIGHT },
    { "MYOPIC",            1, T6H_MYOPIC },
    { "AUDITORIUM",        2, T6H_AUDITORIUM },
    { "ZONE",              2, T6H_ZONE_PARENT },
    { "PUPPET",            1, T6H_PUPPET },
    { "TERSE",             1, T6H_TERSE },
    { "ROBOT",             1, T6H_ROBOT },
    { "SAFE",              1, T6H_SAFE },
    { "TRANSPARENT",       1, T6H_SEETHRU },
    { "SUSPECT",           2, T6H_SUSPECT },
    { "VERBOSE",           1, T6H_VERBOSE },
    { "STAFF",             2, T6H_STAFF },
    { "SLAVE",             2, T6H_SLAVE },
    { "ORPHAN",            3, T6H_ORPHAN },
    { "CONTROL_OK",        2, T6H_CONTROL_OK },
    { "STOP",              2, T6H_STOP_MATCH },
    { "COMMANDS",          2, T6H_HAS_COMMANDS },
    { "PRESENCE",          3, T6H_PRESENCE },
    { "NOBLEED",           2, T6H_NOBLEED },
    { "VACATION",          2, T6H_VACATION },
    { "HEAD",              2, T6H_HEAD_FLAG },
    { "WATCHER",           2, T6H_WATCHER },
    { "HAS_DAILY",         2, T6H_HAS_DAILY },
    { "HAS_STARTUP",       1, T6H_HAS_STARTUP },
    { "HAS_FORWARDLIST",   2, T6H_HAS_FWDLIST },
    { "HAS_LISTEN",        2, T6H_HAS_LISTEN },
    { "HAS_PROPDIR",       3, T6H_HAS_PROPDIR },
    { "HTML",              2, T6H_HTML },
    { "REDIR_OK",          3, T6H_REDIR_OK },
    { "HAS_REDIRECT",      3, T6H_HAS_REDIRECT },
    { "HAS_DARKLOCK",      3, T6H_HAS_DARKLOCK },
    { "SPEECHMOD",         3, T6H_HAS_SPEECHMOD },
    { "MARKER0",           3, T6H_MARK_0 },
    { "MARKER1",           3, T6H_MARK_1 },
    { "MARKER2",           3, T6H_MARK_2 },
    { "MARKER3",           3, T6H_MARK_3 },
    { "MARKER4",           3, T6H_MARK_4 },
    { "MARKER5",           3, T6H_MARK_5 },
    { "MARKER6",           3, T6H_MARK_6 },
    { "MARKER7",           3, T6H_MARK_7 },
    { "MARKER8",           3, T6H_MARK_8 },
    { "MARKER9",           3, T6H_MARK_9 },
    { "COLOR256",          3, T6H_COLOR256 },
    { "COLOR24BIT",        3, T6H_COLOR24BIT },
    { "OPEN_OK",           3, T6H_OPEN_OK },
    { "PLAYER_MAILS",      2, T6H_PLAYER_MAILS },
};

static const T6H4_NAME t6h4_powers[] =
{
    { "announce",          1, T6H_POW_ANNOUNCE },
    { "attr_read",         1, T6H_POW_MDARK_ATTR },
    { "attr_write",        1, T6H_POW_WIZ_ATTR },
    { "boot",              1, T6H_POW_BOOT },
    { "builder",           2, T6H_POW_BUILDER },
    { "chown_anything",    1, T6H_POW_CHOWN_ANY },
    { "cloak",             2, T6H_POW_CLOAK },
    { "control_all",       1, T6H_POW_CONTROL_ALL },
    { "expanded_who",      1, T6H_POW_WIZARD_WHO },
    { "find_unfindable",   1, T6H_POW_FIND_UNFIND },
    { "free_money",        1, T6H_POW_FREE_MONEY },
    { "free_quota",        1, T6H_POW_FREE_QUOTA },
    { "guest",             1, T6H_POW_GUEST },
    { "halt",              1, T6H_POW_HALT },
    { "hide",              1, T6H_POW_HIDE },
    { "idle",              1, T6H_POW_IDLE },
    { "link_any_home",     2, T6H_POW_LINKHOME },
    { "link_to_anything",  2, T6H_POW_LINKTOANY },
    { "link_variable",     2, T6H_POW_LINKVAR },
    { "long_fingers",      1, T6H_POW_LONGFINGERS },
    { "no_destroy",        1, T6H_POW_NO_DESTROY },
    { "open_anywhere",     2, T6H_POW_OPENANYLOC },
    { "pass_locks",        1, T6H_POW_PASS_LOCKS },
    { "poll",              1, T6H_POW_POLL },
    { "prog",              1, T6H_POW_PROG },
    { "quota",             1, T6H_POW_CHG_QUOTAS },
    { "search",            1, T6H_POW_SEARCH },
    { "see_all",           1, T6H_POW_EXAM_ALL },
    { "see_queue",         1, T6H_POW_SEE_QUEUE },
    { "see_hidden",        1, T6H_POW_SEE_HIDDEN },
    { "stat_any",          1, T6H_POW_STAT_ANY },
    { "steal_money",       1, T6H_POW_STEAL },
    { "tel_anywhere",      1, T6H_POW_TEL_ANYWHR },
    { "tel_anything",      1, T6H_POW_TEL_UNRST },
    { "unkillable",        1, T6H_POW_UNKILLABLE },
    { "watch_logins",      1, T6H_POW_WATCH },
    { "comm_all",          1, T6H_POW_COMM_ALL },
    { "use_sql",           2, T6H_POW_USE_SQL },
};

static const struct
{
    const char *pName;
    unsigned    mask;
} t6h4_attr_flags[] =
{
    { "odark",             T6H_AF_ODARK },
    { "dark",              T6H_AF_DARK },
    { "wizard",            T6H_AF_WIZARD },
    { "hidden",            T6H_AF_MDARK },
    { "internal",          T6H_AF_INTERNAL },
    { "ignore",            T6H_AF_NOCMD },
    { "locked",            T6H_AF_LOCK },
    { "deleted",           T6H_AF_DELETED },
    { "no_command",        T6H_AF_NOPROG },
    { "god",               T6H_AF_GOD },
    { "is_lock",           T6H_AF_IS_LOCK },
    { "visual",            T6H_AF_VISUAL },
    { "no_inherit",        T6H_AF_PRIVATE },
    { "html",              T6H_AF_HTML },
    { "no_parse",          T6H_AF_NOPARSE },
    { "regexp",            T6H_AF_REGEXP },
    { "no_clone",          T6H_AF_NOCLONE },
    { "const",             T6H_AF_CONST },
    { "case",              T6H_AF_CASE },
    { "structure",         T6H_AF_STRUCTURE },
    { "default",           T6H_AF_DEFAULT },
    { "no_name",           T6H_AF_NONAME },
    { "rmatch",            T6H_AF_RMATCH },
    { "now",               T6H_AF_NOW },
    { "trace",             T6H_AF_TRACE },
};

static const struct
{
    const char *pName;
    int         iNum;
} t6h4_attrs[] =
{
    { "Aahear",            T6H_A_AAHEAR },
    { "Aclone",            T6H_A_ACLONE },
    { "Aconnect",          T6H_A_ACONNECT },
    { "Adesc",             T6H_A_ADESC },
    { "Adfail",            T6H_A_ADFAIL },
    { "Adisconnect",       T6H_A_ADISCONNECT },
    { "Adrop",             T6H_A_ADROP },
    { "Aefail",            T6H_A_AEFAIL },
    { "Aenter",            T6H_A_AENTER },
    { "Afail",             T6H_A_AFAIL },
    { "Agfail",            T6H_A_AGFAIL },
    { "Ahear",             T6H_A_AHEAR },
    { "Akill",             T6H_A_AKILL },
    { "Aleave",            T6H_A_ALEAVE },
    { "Alfail",            T6H_A_ALFAIL },
    { "Alias",             T6H_A_ALIAS },
    { "Allowance",         T6H_A_ALLOWANCE },
    { "Amail",             T6H_A_AMAIL },
    { "Amhear",            T6H_A_AMHEAR },
    { "Amove",             T6H_A_AMOVE },
    { "Apay",              T6H_A_APAY },
    { "Arfail",            T6H_A_ARFAIL },
    { "Asucc",             T6H_A_ASUCC },
    { "Atfail",            T6H_A_ATFAIL },
    { "Atport",            T6H_A_ATPORT },
    { "Atofail",           T6H_A_ATOFAIL },
    { "Aufail",            T6H_A_AUFAIL },
    { "Ause",              T6H_A_AUSE },
    { "Away",              T6H_A_AWAY },
    { "Charges",           T6H_A_CHARGES },
    { "ChownLock",         T6H_A_LCHOWN },
    { "Comment",           T6H_A_COMMENT },
    { "Conformat",         T6H_A_LCON_FMT },
    { "ControlLock",       T6H_A_LCONTROL },
    { "Cost",              T6H_A_COST },
    { "Daily",             T6H_A_DAILY },
    { "DarkLock",          T6H_A_LDARK },
    { "Desc",              T6H_A_DESC },
    { "DefaultLock",       T6H_A_LOCK },
    { "Destroyer",         T6H_A_DESTROYER },
    { "Dfail",             T6H_A_DFAIL },
    { "Drop",              T6H_A_DROP },
    { "DropLock",          T6H_A_LDROP },
    { "Ealias",            T6H_A_EALIAS },
    { "Efail",             T6H_A_EFAIL },
    { "Enter",             T6H_A_ENTER },
    { "EnterLock",         T6H_A_LENTER },
    { "Exitformat",        T6H_A_LEXITS_FMT },
    { "Exitto",            T6H_A_EXITVARDEST },
    { "Fail",              T6H_A_FAIL },
    { "Filter",            T6H_A_FILTER },
    { "Forwardlist",       T6H_A_FORWARDLIST },
    { "Gfail",             T6H_A_GFAIL },
    { "GiveLock",          T6H_A_LGIVE },
    { "HeardLock",         T6H_A_LHEARD },
    { "HearsLock",         T6H_A_LHEARS },
    { "Idesc",             T6H_A_IDESC },
    { "Idle",              T6H_A_IDLE },
    { "Infilter",          T6H_A_INFILTER },
    { "Inprefix",          T6H_A_INPREFIX },
    { "Kill",              T6H_A_KILL },
    { "KnownLock",         T6H_A_LKNOWN },
    { "KnowsLock",         T6H_A_LKNOWS },
    { "Lalias",            T6H_A_LALIAS },
    { "Last",              T6H_A_LAST },
    { "Lastip",            T6H_A_LASTIP },
    { "Lastpage",          T6H_A_LASTPAGE },
    { "Lastsite",          T6H_A_LASTSITE },
    { "Leave",             T6H_A_LEAVE },
    { "LeaveLock",         T6H_A_LLEAVE },
    { "Lfail",             T6H_A_LFAIL },
    { "LinkLock",          T6H_A_LLINK },
    { "Listen",            T6H_A_LISTEN },
    { "Logindata",         T6H_A_LOGINDATA },
    { "Mailcurf",          T6H_A_MAILCURF },
    { "Mailflags",         T6H_A_MAILFLAGS },
    { "Mailfolders",       T6H_A_MAILFOLDERS },
    { "Mailmsg",           T6H_A_MAILMSG },
    { "Mailsub",           T6H_A_MAILSUB },
    { "Mailsucc",          T6H_A_MAIL },
    { "Mailto",            T6H_A_MAILTO },
    { "MovedLock",         T6H_A_LMOVED },
    { "MovesLock",         T6H_A_LMOVES },
    { "Move",              T6H_A_MOVE },
    { "Name",              T6H_A_NAME },
    { "Nameformat",        T6H_A_NAME_FMT },
    { "Newobjs",           T6H_A_NEWOBJS },
    { "Odesc",             T6H_A_ODESC },
    { "Odfail",            T6H_A_ODFAIL },
    { "Odrop",             T6H_A_ODROP },
    { "Oefail",            T6H_A_OEFAIL },
    { "Oenter",            T6H_A_OENTER },
    { "Ofail",             T6H_A_OFAIL },
    { "Ogfail",            T6H_A_OGFAIL },
    { "Okill",             T6H_A_OKILL },
    { "Oleave",            T6H_A_OLEAVE },
    { "Olfail",            T6H_A_OLFAIL },
    { "Omove",             T6H_A_OMOVE },
    { "Opay",              T6H_A_OPAY },
    { "OpenLock",          T6H_A_LOPEN },
    { "Orfail",            T6H_A_ORFAIL },
    { "Osucc",             T6H_A_OSUCC },
    { "Otfail",            T6H_A_OTFAIL },
    { "Otport",            T6H_A_OTPORT },
    { "Otofail",           T6H_A_OTOFAIL },
    { "Oufail",            T6H_A_OUFAIL },
    { "Ouse",              T6H_A_OUSE },
    { "Oxenter",           T6H_A_OXENTER },
    { "Oxleave",           T6H_A_OXLEAVE },
    { "Oxtport",           T6H_A_OXTPORT },
    { "Pagegroup",         T6H_A_PAGEGROUP },
    { "PageLock",          T6H_A_LPAGE },
    { "ParentLock",        T6H_A_LPARENT },
    { "Pay",               T6H_A_PAY },
    { "Prefix",            T6H_A_PREFIX },
    { "Progcmd",           T6H_A_PROGCMD },
    { "Propdir",           T6H_A_PROPDIR },
    { "Queuemax",          T6H_A_QUEUEMAX },
    { "Quota",             T6H_A_QUOTA },
    { "ReceiveLock",       T6H_A_LRECEIVE },
    { "Reject",            T6H_A_REJECT },
    { "Rfail",             T6H_A_RFAIL },
    { "Rquota",            T6H_A_RQUOTA },
    { "Runout",            T6H_A_RUNOUT },
    { "Semaphore",         T6H_A_SEMAPHORE },
    { "Sex",               T6H_A_SEX },
    { "Signature",         T6H_A_SIGNATURE },
    { "Speechformat",      T6H_A_SPEECHFMT },
    { "SpeechLock",        T6H_A_LSPEECH },
    { "Startup",           T6H_A_STARTUP },
    { "Succ",              T6H_A_SUCC },
    { "TeloutLock",        T6H_A_LTELOUT },
    { "Tfail",             T6H_A_TFAIL },
    { "Timeout",           T6H_A_TIMEOUT },
    { "Tport",             T6H_A_TPORT },
    { "TportLock",         T6H_A_LTPORT },
    { "Tofail",            T6H_A_TOFAIL },
    { "Ufail",             T6H_A_UFAIL },
    { "Use",               T6H_A_USE },
    { "UseLock",           T6H_A_LUSE },
    { "UserLock",          T6H_A_LUSER },
    { "Va",                T6H_A_VA },
    { "Vb",                T6H_A_VA+1 },
    { "Vc",                T6H_A_VA+2 },
    { "Vd",                T6H_A_VA+3 },
    { "Ve",                T6H_A_VA+4 },
    { "Vf",                T6H_A_VA+5 },
    { "Vg",                T6H_A_VA+6 },
    { "Vh",                T6H_A_VA+7 },
    { "Vi",                T6H_A_VA+8 },
    { "Vj",                T6H_A_VA+9 },
    { "Vk",                T6H_A_VA+10 },
    { "Vl",                T6H_A_VA+11 },
    { "Vm",                T6H_A_VA+12 },
    { "Vn",                T6H_A_VA+13 },
    { "Vo",                T6H_A_VA+14 },
    { "Vp",                T6H_A_VA+15 },
    { "Vq",                T6H_A_VA+16 },
    { "Vr",                T6H_A_VA+17 },
    { "Vs",                T6H_A_VA+18 },
    { "Vt",                T6H_A_VA+19 },
    { "Vu",                T6H_A_VA+20 },
    { "Vv",                T6H_A_VA+21 },
    { "Vw",                T6H_A_VA+22 },
    { "Vx",                T6H_A_VA+23 },
    { "Vy",                T6H_A_VA+24 },
    { "Vz",                T6H_A_VA+25 },
    { "Vrml_url",          T6H_A_VRML_URL },
    { "Htdesc",            T6H_A_HTDESC },
    { "*Atrlist",          T6H_A_LIST },
    { "*Password",         T6H_A_PASS },
    { "*Money",            T6H_A_MONEY },
    { "*Invalid",          T6H_A_TEMP },
};

#define T6H4_COUNT(a) (sizeof(a)/sizeof((a)[0]))

// Attributes, flags and powers that did not exist in TinyMUSH 3.2, with the
// number of times that each one was left out.
//
static std::map<std::string, int> t6h4_dropped;
static int t6h4_lineno  = 0;
static int t6h4_nLostCh = 0;

static void Refuse(const char *pReason, const std::string &detail = std::string())
{
    fprintf(stderr, "ERROR: TinyMUSH 4 flatfile, line %d: %s%s%s\n", t6h4_lineno,
        pReason, detail.empty() ? "" : " ", detail.substr(0, 60).c_str());
    exit(1);
}

// The flatfiles of TinyMUSH 3 have one byte per character, and the conversions
// expect it.
//
static const unsigned short cp1252_high[32] =
{
    0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0,      0x017D, 0,
    0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178,
};

// Decode one UTF-8 character.  Returns its length, or 0 if it is not valid.
//
static size_t DecodeUTF8(const char *pText, size_t nText, uint32_t *pch)
{
    const unsigned char *p = (const unsigned char *)pText;
    size_t n;
    uint32_t ch, chMin;

    if (p[0] < 0x80)
    {
        *pch = p[0];
        return 1;
    }
    else if (0xC0 == (p[0] & 0xE0)) { n = 2; ch = p[0] & 0x1F; chMin = 0x80;    }
    else if (0xE0 == (p[0] & 0xF0)) { n = 3; ch = p[0] & 0x0F; chMin = 0x800;   }
    else if (0xF0 == (p[0] & 0xF8)) { n = 4; ch = p[0] & 0x07; chMin = 0x10000; }
    else
    {
        return 0;
    }
    if (nText < n)
    {
        return 0;
    }
    for (size_t i = 1; i < n; i++)
    {
        if (0x80 != (p[i] & 0xC0))
        {
            return 0;
        }
        ch = (ch << 6) | (p[i] & 0x3F);
    }
    if (  ch < chMin
       || 0x10FFFF < ch
       || (0xD800 <= ch && ch <= 0xDFFF))
    {
        return 0;
    }
    *pch = ch;
    return n;
}

static bool IsUTF8(const std::string &text)
{
    uint32_t ch;
    for (size_t i = 0; i < text.size(); )
    {
        size_t n = DecodeUTF8(text.data() + i, text.size() - i, &ch);
        if (0 == n)
        {
            return false;
        }
        i += n;
    }
    return true;
}

static std::string ToWindows1252(const std::string &text)
{
    std::string out;
    uint32_t ch;
    for (size_t i = 0; i < text.size(); )
    {
        i += DecodeUTF8(text.data() + i, text.size() - i, &ch);
        if (ch < 0x80 || (0xA0 <= ch && ch <= 0xFF))
        {
            out.push_back((char)ch);
            continue;
        }
        int j = 0;
        while (j < 32 && cp1252_high[j] != ch)
        {
            j++;
        }
        if (j < 32)
        {
            out.push_back((char)(0x80 + j));
        }
        else
        {
            out.push_back('?');
            t6h4_nLostCh++;
        }
    }
    return out;
}

static uint32_t Crc32(const std::string &text, size_t n)
{
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < n; i++)
    {
        crc ^= (unsigned char)text[i];
        for (int k = 0; k < 8; k++)
        {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320UL : 0);
        }
    }
    return ~crc;
}

static int ParseInt(const std::string &text)
{
    char *pEnd;
    errno = 0;
    long n = strtol(text.c_str(), &pEnd, 10);
    if (  text.empty()
       || '\0' != *pEnd
       || 0 != errno
       || n < -2147483647L-1
       || 2147483647L < n)
    {
        Refuse("not a number:", text);
    }
    return (int)n;
}

static unsigned ParseHex(const std::string &text)
{
    if (  text.size() < 3
       || 10 < text.size()
       || 0 != text.compare(0, 2, "0x")
       || std::string::npos != text.find_first_not_of("0123456789abcdefABCDEF", 2))
    {
        Refuse("unknown name:", text);
    }
    return (unsigned)strtoul(text.c_str() + 2, NULL, 16);
}

// A date is in UTC, or a number of seconds since 1970.
//
static int ParseDate(const std::string &text)
{
    struct tm utc;
    int nUsed = 0;
    memset(&utc, 0, sizeof(utc));
    if (  6 == sscanf(text.c_str(), "%4d-%2d-%2dT%2d:%2d:%2dZ%n",
                      &utc.tm_year, &utc.tm_mon, &utc.tm_mday,
                      &utc.tm_hour, &utc.tm_min, &utc.tm_sec, &nUsed)
       && (size_t)nUsed == text.size())
    {
        utc.tm_year -= 1900;
        utc.tm_mon--;
        return (int)timegm(&utc);
    }
    return ParseInt(text);
}

// Read a text between quotes which starts at *pi, and move *pi after it.
//
static std::string ParseQuoted(const std::string &line, size_t *pi)
{
    std::string out;
    size_t i = *pi;
    if (  line.size() <= i
       || '"' != line[i])
    {
        Refuse("a text between quotes is missing");
    }
    for (i++; i < line.size() && '"' != line[i]; i++)
    {
        char ch = line[i];
        if ('\\' == ch)
        {
            if (line.size() <= ++i)
            {
                break;
            }
            switch (line[i])
            {
            case 'n':  ch = '\n';   break;
            case 'r':  ch = '\r';   break;
            case 't':  ch = '\t';   break;
            case 'e':  ch = '\x1B'; break;
            case '"':
            case '\\': ch = line[i]; break;
            case 'x':
                if (  line.size() <= i + 2
                   || !isxdigit((unsigned char)line[i+1])
                   || !isxdigit((unsigned char)line[i+2]))
                {
                    Refuse("an escape sequence is not valid");
                }
                ch = (char)strtol(line.substr(i + 1, 2).c_str(), NULL, 16);
                i += 2;
                if ('\0' == ch)
                {
                    Refuse("an escape sequence is not valid");
                }
                break;
            default:
                Refuse("an escape sequence is not valid");
            }
        }
        out.push_back(ch);
    }
    if (line.size() <= i)
    {
        Refuse("the end of a text is missing");
    }
    *pi = i + 1;
    return out;
}

static unsigned ParseAttrFlags(const std::string &text)
{
    unsigned flags = 0;
    for (size_t i = 0; i < text.size(); )
    {
        size_t j = text.find(',', i);
        if (std::string::npos == j)
        {
            j = text.size();
        }
        std::string name = text.substr(i, j - i);
        size_t k = 0;
        while (  k < T6H4_COUNT(t6h4_attr_flags)
              && name != t6h4_attr_flags[k].pName)
        {
            k++;
        }
        flags |= (k < T6H4_COUNT(t6h4_attr_flags)) ? t6h4_attr_flags[k].mask : ParseHex(name);
        i = j + 1;
    }
    return flags;
}

// The names of the flags or of the powers of an object, or word2:0x40 for bits
// without a name.
//
static void ParseBits(const std::string &text, const char *pKind,
    const T6H4_NAME *pNames, size_t nNames, unsigned *aWords, int nWords)
{
    for (size_t i = 0; i < text.size(); )
    {
        size_t j = text.find(' ', i);
        if (std::string::npos == j)
        {
            j = text.size();
        }
        std::string name = text.substr(i, j - i);
        i = j + 1;
        if (name.empty())
        {
            continue;
        }

        size_t k = 0;
        while (  k < nNames
              && 0 != strcasecmp(name.c_str(), pNames[k].pName))
        {
            k++;
        }
        if (k < nNames)
        {
            aWords[pNames[k].iWord - 1] |= pNames[k].mask;
        }
        else if (  6 < name.size()
                && 0 == name.compare(0, 4, "word")
                && '1' <= name[4]
                && name[4] < '1' + nWords
                && ':' == name[5])
        {
            aWords[name[4] - '1'] |= ParseHex(name.substr(6));
        }
        else
        {
            t6h4_dropped[std::string(pKind) + " " + name]++;
        }
    }
}

typedef std::map<std::string, int> NameToNumber;

static std::string Upper(std::string text)
{
    for (size_t i = 0; i < text.size(); i++)
    {
        text[i] = (char)toupper((unsigned char)text[i]);
    }
    return text;
}

// The server sets these by itself when it reads the attribute.
//
static void FlagsOfAttr(int iNum, unsigned *aFlags)
{
    switch (iNum)
    {
    case T6H_A_STARTUP:     aFlags[0] |= T6H_HAS_STARTUP;   break;
    case T6H_A_DAILY:       aFlags[1] |= T6H_HAS_DAILY;     break;
    case T6H_A_LISTEN:      aFlags[1] |= T6H_HAS_LISTEN;    break;
    case T6H_A_FORWARDLIST: aFlags[1] |= T6H_HAS_FWDLIST;   break;
    case T6H_A_PROPDIR:     aFlags[2] |= T6H_HAS_PROPDIR;   break;
    case T6H_A_SPEECHFMT:   aFlags[2] |= T6H_HAS_SPEECHMOD; break;
    }
}

class T6H4_READER
{
public:
    T6H4_READER(const std::string &text) : m_text(text), m_iNext(0) {}

    // The next line which is not empty, without its end of line.
    //
    std::string Line()
    {
        std::string line;
        do
        {
            if (m_text.size() <= m_iNext)
            {
                Refuse("the end of the file is missing");
            }
            m_iLine = m_iNext;
            size_t j = m_text.find('\n', m_iNext);
            if (std::string::npos == j)
            {
                j = m_text.size();
            }
            line = m_text.substr(m_iNext, j - m_iNext);
            m_iNext = j + 1;
            t6h4_lineno++;
        } while (line.empty());
        return line;
    }

    // +END has the size and the CRC-32 of all that precedes it.  Who changes a
    // file by hand leaves +END alone.
    //
    void CheckEnd(const std::string &line)
    {
        if ("+END" == line)
        {
            return;
        }
        unsigned long nSize = 0;
        unsigned int crc = 0;
        char chExtra;
        if (  2 != sscanf(line.c_str(), "+END %lu %8x%c", &nSize, &crc, &chExtra)
           || nSize != m_iLine
           || crc != Crc32(m_text, m_iLine))
        {
            Refuse("the file is cut or damaged: its checksum is wrong");
        }
    }

    void Header();
    void Attributes();
    void Object(const std::string &line);

private:
    void Attribute(T6H_OBJECTINFO *poi, int dbOwner, const std::string &line,
        unsigned *aFlags, vector<T6H_ATTRINFO *> *pvai);

    const std::string &m_text;
    size_t       m_iNext;
    size_t       m_iLine;
    NameToNumber m_numbers;
};

void T6H4_READER::Header()
{
    std::string line = Line();
    if (line != T6H4_MAGIC T6H4_VERSION)
    {
        Refuse("unknown version of the format:", line);
    }

    for (line = Line(); line != "+ATTRIBUTES"; line = Line())
    {
        size_t i = line.find(' ');
        std::string name  = line.substr(0, i);
        std::string value = (std::string::npos == i) ? "" : line.substr(i + 1);
        if ('+' == line[0])
        {
            Refuse("the attributes are missing");
        }
        else if (  "charset" == name
                && "legacy" != value
                && "utf-8" != value)
        {
            Refuse("unknown character set:", value);
        }
        else if ("record-players" == name)
        {
            g_t6hgame.SetRecordPlayers(ParseInt(value));
        }
    }
}

void T6H4_READER::Attributes()
{
    for (size_t i = 0; i < T6H4_COUNT(t6h4_attrs); i++)
    {
        m_numbers[Upper(t6h4_attrs[i].pName)] = t6h4_attrs[i].iNum;
    }

    int nNext = A_USER_START;
    std::set<int> seen;
    for (std::string line = Line(); line != "+OBJECTS"; line = Line())
    {
        size_t i = line.find(' ', 10);
        if (  0 != line.compare(0, 10, "attribute ")
           || std::string::npos == i)
        {
            Refuse("not the definition of an attribute:", line);
        }
        int iNum = ParseInt(line.substr(10, i - 10));
        i++;
        std::string name = ParseQuoted(line, &i);
        unsigned flags = (i < line.size()) ? ParseAttrFlags(line.substr(i + 1)) : 0;
        if (  iNum < A_USER_START
           || 2147483647 == iNum
           || !seen.insert(iNum).second
           || !m_numbers.insert(NameToNumber::value_type(Upper(name), iNum)).second)
        {
            Refuse("this attribute is there twice, or its number is not valid:", name);
        }
        char aPrefix[32];
        snprintf(aPrefix, sizeof(aPrefix), "%d:", (int)flags);
        g_t6hgame.AddNumAndName(iNum, StringClone((aPrefix + name).c_str()));
        if (nNext <= iNum)
        {
            nNext = iNum + 1;
        }
    }
    g_t6hgame.SetNextAttr(nNext);
}

// &<name> or &#<number>, owner=<number>, flags=<names>, then the text.
//
void T6H4_READER::Attribute(T6H_OBJECTINFO *poi, int dbOwner, const std::string &line,
    unsigned *aFlags, vector<T6H_ATTRINFO *> *pvai)
{
    size_t i = line.find(' ');
    if (std::string::npos == i)
    {
        Refuse("the text of this attribute is missing:", line);
    }
    std::string name = line.substr(1, i - 1);
    i++;

    unsigned flags = 0;
    if (0 == line.compare(i, 6, "owner="))
    {
        size_t j = line.find(' ', i);
        dbOwner = ParseInt(line.substr(i + 6, (std::string::npos == j) ? j : j - i - 6));
        i = (std::string::npos == j) ? line.size() : j + 1;
    }
    if (0 == line.compare(i, 6, "flags="))
    {
        size_t j = line.find(' ', i);
        flags = ParseAttrFlags(line.substr(i + 6, (std::string::npos == j) ? j : j - i - 6));
        i = (std::string::npos == j) ? line.size() : j + 1;
    }
    std::string text = ParseQuoted(line, &i);

    int iNum;
    if ('#' == name[0])
    {
        iNum = ParseInt(name.substr(1));
    }
    else
    {
        NameToNumber::const_iterator it = m_numbers.find(Upper(name));
        iNum = (m_numbers.end() == it) ? 0 : it->second;
    }
    if (iNum <= 0)
    {
        t6h4_dropped["attribute " + name]++;
        return;
    }

    // Older flatfiles have the default lock in the header of the object.
    //
    if (T6H_A_LOCK == iNum)
    {
        char *pKey = StringClone(text.c_str());
        T6H_LOCKEXP *ple = t6hl_ParseKey(pKey);
        if (NULL == ple)
        {
            fprintf(stderr, "WARNING: Lock key '%s' is not valid.\n", text.c_str());
        }
        else
        {
            poi->SetDefaultLock(ple);
        }
        free(pKey);
        return;
    }

    FlagsOfAttr(iNum, aFlags);
    T6H_ATTRINFO *pai = new T6H_ATTRINFO;
    pai->SetNumOwnerFlagsAndValue(iNum, dbOwner, (int)flags, StringClone(text.c_str()));
    pvai->push_back(pai);
}

void T6H4_READER::Object(const std::string &first)
{
    static const char *aTypes[] = { "room", "thing", "exit", "player", "zone", "garbage" };

    if (0 != first.compare(0, 7, "object "))
    {
        Refuse("an object is expected instead of", first);
    }
    int dbRef = ParseInt(first.substr(7));
    if (  dbRef < 0
       || 2147483647 == dbRef
       || g_t6hgame.m_mObjects.end() != g_t6hgame.m_mObjects.find(dbRef))
    {
        Refuse("the number of this object is not valid:", first);
    }

    int iNow = (int)time(NULL);
    T6H_OBJECTINFO *poi = new T6H_OBJECTINFO;
    poi->SetRef(dbRef);
    poi->SetLocation(T6H_NOTHING);
    poi->SetZone(T6H_NOTHING);
    poi->SetContents(T6H_NOTHING);
    poi->SetExits(T6H_NOTHING);
    poi->SetLink(T6H_NOTHING);
    poi->SetNext(T6H_NOTHING);
    poi->SetParent(T6H_NOTHING);
    poi->SetOwner(1);
    poi->SetPennies(0);
    poi->SetAccessed(iNow);
    poi->SetModified(iNow);
    poi->SetCreated(iNow);

    int iType = -1;
    unsigned aFlags[3] = { 0, 0, 0 };
    unsigned aPowers[2] = { 0, 0 };
    std::vector<std::string> attrs;

    std::string line;
    for (line = Line(); line != "end"; line = Line())
    {
        if ('&' == line[0])
        {
            // The owner of the object may come later.
            //
            attrs.push_back(line);
            continue;
        }
        size_t i = line.find(' ');
        std::string name  = line.substr(0, i);
        std::string value = (std::string::npos == i) ? "" : line.substr(i + 1);
        if ("type" == name)
        {
            for (iType = 0; iType < (int)T6H4_COUNT(aTypes) && value != aTypes[iType]; iType++)
            {
                ; // Nothing.
            }
            if ((int)T6H4_COUNT(aTypes) == iType)
            {
                Refuse("unknown type:", value);
            }
        }
        else if ("name" == name)
        {
            i++;
            poi->SetName(StringClone(ParseQuoted(line, &i).c_str()));
        }
        else if ("location" == name) poi->SetLocation(ParseInt(value));
        else if ("zone"     == name) poi->SetZone(ParseInt(value));
        else if ("contents" == name) poi->SetContents(ParseInt(value));
        else if ("exits"    == name) poi->SetExits(ParseInt(value));
        else if ("link"     == name) poi->SetLink(ParseInt(value));
        else if ("next"     == name) poi->SetNext(ParseInt(value));
        else if ("owner"    == name) poi->SetOwner(ParseInt(value));
        else if ("parent"   == name) poi->SetParent(ParseInt(value));
        else if ("money"    == name) poi->SetPennies(ParseInt(value));
        else if ("accessed" == name) poi->SetAccessed(ParseDate(value));
        else if ("modified" == name) poi->SetModified(ParseDate(value));
        else if ("created"  == name) poi->SetCreated(ParseDate(value));
        else if ("flags"    == name) ParseBits(value, "flag", t6h4_flags, T6H4_COUNT(t6h4_flags), aFlags, 3);
        else if ("powers"   == name) ParseBits(value, "power", t6h4_powers, T6H4_COUNT(t6h4_powers), aPowers, 2);
        else
        {
            Refuse("unknown field:", name);
        }
    }
    if (  iType < 0
       || NULL == poi->m_pName)
    {
        Refuse("the type or the name of this object is missing:", first);
    }

    if (!attrs.empty())
    {
        vector<T6H_ATTRINFO *> *pvai = new vector<T6H_ATTRINFO *>;
        for (size_t i = 0; i < attrs.size(); i++)
        {
            Attribute(poi, poi->m_dbOwner, attrs[i], aFlags, pvai);
        }
        poi->SetAttrs(pvai->size(), pvai);
    }

    poi->SetFlags1((int)((aFlags[0] & ~(unsigned)T6H_TYPE_MASK) | (unsigned)iType));
    poi->SetFlags2((int)aFlags[1]);
    poi->SetFlags3((int)aFlags[2]);
    poi->SetPowers1((int)aPowers[0]);
    poi->SetPowers2((int)aPowers[1]);
    g_t6hgame.AddObject(poi);
}

bool t6h4_IsMagic(const char *pLine)
{
    return 0 == strncmp(pLine, T6H4_MAGIC, sizeof(T6H4_MAGIC) - 1);
}

void t6h4_Load(FILE *fp)
{
    std::string text;
    char aBuffer[65536];
    size_t n;
    while (0 < (n = fread(aBuffer, 1, sizeof(aBuffer), fp)))
    {
        text.append(aBuffer, n);
    }
    if (std::string::npos != text.find('\0'))
    {
        Refuse("this is not a text file");
    }

    // The checksum is that of the original bytes, so look at it first.
    //
    {
        T6H4_READER check(text);
        std::string line;
        do
        {
            line = check.Line();
        } while (0 != line.compare(0, 4, "+END"));
        check.CheckEnd(line);
    }
    t6h4_lineno = 0;

    // 'legacy' may still have other bytes than ASCII: these are UTF-8, or else
    // Windows-1252.
    //
    if (IsUTF8(text))
    {
        text = ToWindows1252(text);
    }

    g_t6hgame.SetFlags(T6H_MANDFLAGS_V1 | T6H_V_TQUOTAS | T6H_V_TIMESTAMPS | T6H_V_VISUALATTRS | T6H_V_CREATETIME | 1);
    g_t6hgame.SawExtraEscapes();

    T6H4_READER reader(text);
    reader.Header();
    reader.Attributes();
    int dbMax = -1;
    for (std::string line = reader.Line(); 0 != line.compare(0, 4, "+END"); line = reader.Line())
    {
        reader.Object(line);
        dbMax = g_t6hgame.m_mObjects.rbegin()->first;
    }
    if (dbMax < 0)
    {
        Refuse("there is no object");
    }
    g_t6hgame.SetSizeHint(dbMax + 1);

    fprintf(stderr, "INFO: Flatfile produced by TinyMUSH 4, read as a TinyMUSH 3.2 game.\n");
    for (std::map<std::string, int>::const_iterator it = t6h4_dropped.begin(); it != t6h4_dropped.end(); ++it)
    {
        fprintf(stderr, "WARNING: Left out, not in TinyMUSH 3.2: %s (%d times).\n", it->first.c_str(), it->second);
    }
    if (0 < t6h4_nLostCh)
    {
        fprintf(stderr, "WARNING: %d characters are not in Windows-1252 and became '?'.\n", t6h4_nLostCh);
    }
}
