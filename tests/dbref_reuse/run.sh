#!/bin/bash
#
#   run.sh — a recycled dbref must not inherit what the old object was for.
#
#   Several tables outside of the object database remember an object by its
#   dbref: @function, @addcommand, @cron, @walk/@patrol, the object of a
#   channel, and the configuration parameters which name an object.  @dbck does
#   not repair any of them, so destroying the object has to.
#
#   Each case links an object, destroys it, and gives its dbref to another
#   object.  Every case first asserts that the dbref really was recycled;
#   without that, all of this passes for the wrong reason.
#
#   WHY THIS IS NOT IN testcases/
#
#   It needs @dbck and God-only @admin directives, which a smoke object cannot
#   run and which would disturb the rest of that database.  The two comsys
#   implementations also each clear their own channels.
#
#   MUX_BIN=<dir> runs it against another build.
#
set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
BIN="${MUX_BIN:-$REPO_ROOT/mux/game/bin}"
WORK="$SCRIPT_DIR/work"

if command -v timeout >/dev/null 2>&1; then
    TIMEOUT="timeout 60"
elif command -v gtimeout >/dev/null 2>&1; then
    TIMEOUT="gtimeout 60"
else
    TIMEOUT=""
fi

if [ ! -x "$BIN/muxscript" ]; then
    echo "SKIP: $BIN/muxscript not found (run 'make install' first)."
    exit 0
fi

ok()   { echo "ok - $1"; }
nope() { echo "not ok - $1"
         [ -n "${2:-}" ] && echo "  $2"; return 0; }

has()   { if grep -qF -- "$2" "$OUT"; then ok "$MODE: $1"
          else nope "$MODE: $1" "missing: $2"; fi; }
hasnt() { if grep -qF -- "$2" "$OUT"; then nope "$MODE: $1" "found: $2"
          else ok "$MODE: $1"; fi; }

# $1 = mode, $2 = case, stdin = commands.  Leaves the output in $OUT.
run() {
    local dir="$WORK/$1-$2"
    mkdir -p "$dir/data"
    cp "$REPO_ROOT/mux/game/alias.conf" "$REPO_ROOT/mux/game/compat.conf" "$dir/"
    ln -s "$BIN" "$dir/bin"
    ln -s "$REPO_ROOT/mux/game/text" "$dir/text"
    {
        echo "input_database  data/t.db"
        echo "output_database data/t.db.new"
        echo "crash_database  data/t.db.CRASH"
        echo "mail_database   data/mail.db"
        echo "comsys_database data/comsys.db"
        echo "port 6286"
        echo "mud_name DbrefReuse"
        echo "include alias.conf"
        echo "include compat.conf"
        case "$1" in
            module) echo "module comsys_mod" ;;
            nojit)  echo "jit_eval_brackets 0" ;;
        esac
    } > "$dir/t.conf"
    cat > "$dir/in.txt"
    echo "think FINISHED" >> "$dir/in.txt"
    OUT="$dir/out"
    ( cd "$dir" || exit 1
      LD_LIBRARY_PATH="$BIN" $TIMEOUT "$BIN/muxscript" -g . -c t.conf \
          < in.txt > out 2>&1 )
    grep -qF FINISHED "$OUT" || nope "$1: $2 ran to the end" "see $OUT"

    # Assert we got the comsys we asked for.
    #
    local want="Comsys: using built-in engine implementation."
    [ "$1" = "module" ] && want="Comsys: using module implementation."
    grep -qF "$want" "$OUT" || nope "$1: $2 comsys" "missing: $want"
}

# Holder is linked and then destroyed.  Taker gets its dbref and belongs to
# Mallory.
MAKE='@pcreate Mallory=mallorypw
@create Holder
think set=[set(me,HOLDREF:[num(Holder)])]'
RECYCLE='@destroy/instant/override Holder
@dbck
@create Taker
@chown Taker=*Mallory
@set Taker=!halt
think recycled=[strmatch(num(Taker),v(HOLDREF))]'

rm -rf "$WORK"; mkdir -p "$WORK"

MODES="engine nojit"
if [ -r "$BIN/comsys_mod.so" ] || [ -r "$BIN/comsys_mod.dll" ]; then
    MODES="$MODES module"
fi

# The modes do not share anything, so they run at the same time.
#
cases() {

run "$MODE" function <<EOF
$MAKE
&FN Holder=original
@function reusefn=Holder/FN
&OTHER me=survivor
@function otherfn=me/OTHER
think before=[reusefn()]
$RECYCLE
&FN Taker=[set(*Mallory,wizard)]
think after=[reusefn()]
think wizard=[hasflag(*Mallory,wizard)]
think other=[otherfn()]
EOF
has   "@function worked before"                 "before=original"
has   "@function dbref was recycled"            "recycled=1"
has   "@function is gone with its object"       "after=#-1 FUNCTION (REUSEFN) NOT FOUND"
has   "@function did not run as the caller"     "wizard=0"
has   "@function of another object remains"     "other=survivor"

run "$MODE" addcommand <<EOF
$MAKE
&CMD Holder=\$xreuse *:@pemit %#=ORIGINAL %0
@addcommand xreuse=Holder/CMD
xreuse one
@wait 1=@switch 1=1,{$(echo "$RECYCLE" | sed '$d' | tr '\n' ';')&CMD Taker=\$xreuse *:@pemit %#=HIJACKED}
@wait 2=think recycled=[strmatch(num(Taker),v(HOLDREF))] armed=[hasattr(Taker,CMD)]
@wait 3=xreuse two
@wait 4=@listcommands xreuse
@wait 5=@delcommand xreuse
@wait 6=@listcommands xreuse
EOF
has   "@addcommand worked before"               "ORIGINAL one"
has   "@addcommand dbref was recycled"          "recycled=1 armed=1"
hasnt "@addcommand does not run the new object" "HIJACKED"
has   "@addcommand is disconnected"             "xreuse: #-1/CMD"
has   "@delcommand still removes it"            "xreuse not found in command table."

run "$MODE" cron <<EOF
$MAKE
&VA Holder=think cron
@cron Holder/VA=* * * * *
@crontab
$RECYCLE
@crontab
EOF
has   "@cron entry existed"                     "1 cron entry matched."
has   "@cron dbref was recycled"                "recycled=1"
has   "@cron entry is gone with its object"     "0 cron entries matched."

run "$MODE" patrol <<EOF
$MAKE
@dig/teleport A
drop Holder
@patrol Holder=[loc(me)] #0
$RECYCLE
drop Taker
@wait 3=think waited
EOF
has   "@patrol started"                         "begins patrolling"
has   "@patrol dbref was recycled"              "recycled=1"
has   "@patrol had time to move"                "waited"
hasnt "@patrol does not move the new object"    "Taker can"

run "$MODE" channel <<EOF
$MAKE
@ccreate Priv
@cset/object Priv=Holder
addcom pr=Priv
&MOGRIFY\`BLOCK Holder=HELD %2
pr before
$RECYCLE
&MOGRIFY\`BLOCK Taker=TAPPED %2
pr secret
EOF
has   "channel object worked before"            "HELD before"
has   "channel dbref was recycled"              "recycled=1"
has   "channel still delivers"                  "secret"
hasnt "channel does not follow the dbref"       "TAPPED"

# @destroy refuses an object that the configuration names.
#
run "$MODE" refuse <<EOF
@create Holder
@admin thing_parent=[num(Holder)]
@destroy/instant/override Holder
think still=[name(config(thing_parent))]
@admin thing_parent=#-1
@destroy/instant/override Holder
EOF
has   "@destroy refuses a configured object"    "destroy that!"
has   "configured object remains"               "still=Holder"
has   "@destroy accepts it once unset"          "Destroyed Holder"

# There are other ways to destroy one, such as naming it once it is GOING.
#
run "$MODE" config <<EOF
$MAKE
@destroy Holder
@admin thing_parent=[v(HOLDREF)]
@admin player_parent=[v(HOLDREF)]
@admin global_error_obj=[v(HOLDREF)]
@admin hook_obj=[v(HOLDREF)]
think named=[strmatch(config(hook_obj),v(HOLDREF))]
@dbck
@create Taker
think recycled=[strmatch(num(Taker),v(HOLDREF))]
&VA Taker=LEAKED %0
think conf=[config(thing_parent)] [config(player_parent)] [config(global_error_obj)] [config(hook_obj)]
@create Child
think parent=[parent(Child)]
thisisnotacommand
EOF
has   "configuration named the object"          "named=1"
has   "configuration dbref was recycled"        "recycled=1"
has   "configuration is reset"                  "conf=#-1 #-1 #-1 #-1"
has   "new objects do not inherit from it"      "parent=#-1"
hasnt "error object does not follow the dbref"  "LEAKED this"
has   "the reset is logged"                     "thing_parent named #"

echo "ran $MODE"
}

for MODE in $MODES; do
    cases > "$WORK/$MODE.tap" 2>&1 &
done
wait

nfail=0
for MODE in $MODES; do
    cat "$WORK/$MODE.tap"
    if ! grep -qx "ran $MODE" "$WORK/$MODE.tap"; then
        echo "not ok - $MODE did not finish"
        nfail=$((nfail+1))
    fi
done
npass=$(cat "$WORK"/*.tap | grep -c '^ok ')
nfail=$((nfail + $(cat "$WORK"/*.tap | grep -c '^not ok ')))

echo "=== dbref reuse: $npass passed, $nfail failed ==="
[ "$nfail" -eq 0 ] || exit 1
rm -rf "$WORK"
exit 0
