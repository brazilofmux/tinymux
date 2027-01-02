#!/bin/sh
# Omega converter test pool.
#
# Builds ../omega if needed, then exercises three classes of behavior against
# the committed fixtures:
#
#   1. Idempotent round-trip   - reading and rewriting a flatfile at the same
#                                version reproduces it byte-for-byte.
#   2. Color form fidelity     - 24-bit color survives v5<->v4<->v3 migration
#                                (the delta <-> two-code-point boundary).
#   3. Cross-family conversion - every supported conversion path runs cleanly
#                                and produces non-empty output.
#
# Exits non-zero if any check fails.

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
conv=$here/..
omega=$conv/omega
fix=$here/fixtures

if [ ! -x "$omega" ]; then
    echo "# building omega ..."
    ( cd "$conv" && make ) || { echo "Bail out! build failed"; exit 1; }
fi

tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

pass=0
fail=0

ok()   { pass=$((pass + 1)); echo "ok $((pass + fail)) - $1"; }
nok()  { fail=$((fail + 1)); echo "not ok $((pass + fail)) - $1"; }

# same(desc, a, b): assert two files are byte-identical.
same() {
    if cmp -s "$2" "$3"; then ok "$1"; else nok "$1 (files differ)"; fi
}

# conv(out, args...): run omega quietly; echo "ok" on success else "".
conv_ok() {
    out=$1; shift
    if "$omega" "$@" "$out" >/dev/null 2>&1 && [ -s "$out" ]; then
        echo ok
    fi
}

# verBuild(out, ver, src): produce src at TinyMUX version ver.
verBuild() { "$omega" -v "$2" "$3" "$1" >/dev/null 2>&1; }

# verOf(file): print the TinyMUX flatfile version (low byte of +X header).
verOf() {
    n=$(head -n 1 "$1" | sed -n 's/^+X\([0-9][0-9]*\).*/\1/p')
    [ -n "$n" ] && echo $((n % 256))
}

# detect(file): print omega's "Detected input:" label for file.
detect() { "$omega" "$1" /dev/null 2>&1 | sed -n 's/^Detected input: //p'; }

# wantDetect(desc, file, substring): assert the detected label contains substring.
wantDetect() {
    d=$(detect "$2")
    case $d in
        *"$3"*) ok "$1" ;;
        *)      nok "$1 (detected '$d', wanted '$3')" ;;
    esac
}

echo "# 1. idempotent round-trip"
for f in "$fix"/*.flat; do
    name=$(basename "$f")
    # TinyMUSH 4 is read, but written as TinyMUSH 3.2: see section 14.
    [ "$name" = t6h-4.flat ] && continue
    "$omega" "$f" "$tmp/rt" >/dev/null 2>&1
    same "round-trip $name" "$f" "$tmp/rt"
done

echo "# 2. color form fidelity (v5 <-> v4 <-> v3)"
color=$fix/t5x-v5-color.flat
# v5 -> v4 -> v5 must reproduce the original v5 bytes.
verBuild "$tmp/c_v4" 4 "$color"
verBuild "$tmp/c_v4_v5" 5 "$tmp/c_v4"
same "v5->v4->v5 preserves 24-bit color" "$color" "$tmp/c_v4_v5"
# v5 -> v3 -> v5 (v3 also uses the delta form).
verBuild "$tmp/c_v3" 3 "$color"
verBuild "$tmp/c_v3_v5" 5 "$tmp/c_v3"
same "v5->v3->v5 preserves 24-bit color" "$color" "$tmp/c_v3_v5"
# v4 -> v5 -> v4 must reproduce the delta form.
verBuild "$tmp/c_v4_v5_v4" 4 "$tmp/c_v4_v5"
same "v4->v5->v4 preserves delta form" "$tmp/c_v4" "$tmp/c_v4_v5_v4"

echo "# 3. version ladder produces the requested version"
for v in 1 2 3 4 5; do
    verBuild "$tmp/lad" "$v" "$fix/t5x-v5.flat"
    got=$(verOf "$tmp/lad")
    if [ "$got" = "$v" ]; then ok "-v $v writes version $v"
    else nok "-v $v wrote version ${got:-?}"; fi
done

echo "# 4. auto-detection identifies each fixture's family/version"
wantDetect "detect t5x-v5.flat as TinyMUX v5"        "$fix/t5x-v5.flat"       "TinyMUX v5"
wantDetect "detect t5x-v5-color.flat as TinyMUX v5"  "$fix/t5x-v5-color.flat" "TinyMUX v5"
wantDetect "detect p6h-new.flat as PennMUSH"         "$fix/p6h-new.flat"      "PennMUSH"
wantDetect "detect t6h-3.1.flat as TinyMUSH"         "$fix/t6h-3.1.flat"      "TinyMUSH"
wantDetect "detect r7h-v7.flat as RhostMUSH"         "$fix/r7h-v7.flat"       "RhostMUSH"

echo "# 5. TinyMUSH version ladder"
# 3.0 / 3.1 / 3.2 are distinguished by header feature flags.
for spec in "3.0=TinyMUSH 3.0" "3.1p4=3.1p0 to 3.1p4" "3.2=3.2 or later"; do
    id=${spec%%=*}; want=${spec#*=}
    "$omega" -o tinymush -v "$id" "$fix/t5x-v5.flat" "$tmp/t6" >/dev/null 2>&1
    wantDetect "t6h -v $id produces '$want'" "$tmp/t6" "$want"
done
# 3.1p4 vs 3.1p6 differ only by the extra-escape style of attribute content; on
# escape-free data 3.1p6 re-detects as the 3.1p4 bucket.  (A byte compare would
# be flaky -- the TinyMUSH writer embeds wall-clock timestamps.)
"$omega" -o tinymush -v 3.1p6 "$fix/t5x-v5.flat" "$tmp/t6b" >/dev/null 2>&1
wantDetect "t6h -v 3.1p6 coincides with 3.1p4 on escape-free data" "$tmp/t6b" "3.1p0 to 3.1p4"

echo "# 6. PennMUSH new->old downgrade is rejected (known limitation)"
if "$omega" -o pennmush -v old "$fix/p6h-new.flat" "$tmp/p" >/dev/null 2>&1; then
    nok "p6h -v old should be rejected"
else
    ok "p6h -v old rejected cleanly (no crash)"
fi

echo "# 7. cross-family conversions run cleanly (both directions)"
# TinyMUX -> every family.
for from in t5x-v5.flat t5x-v5-color.flat; do
    for to in pennmush tinymush rhostmush tinymux; do
        if [ "$(conv_ok "$tmp/cf" -o "$to" "$fix/$from")" = ok ]; then
            ok "$from -> $to"
        else
            nok "$from -> $to (nonzero exit or empty output)"
        fi
    done
done
# Every family -> TinyMUX.
for from in p6h-new.flat t6h-3.1.flat t6h-4.flat r7h-v7.flat; do
    if [ "$(conv_ok "$tmp/cf" -o tinymux "$fix/$from")" = ok ]; then
        ok "$from -> tinymux"
    else
        nok "$from -> tinymux (nonzero exit or empty output)"
    fi
done

echo "# 8. extraction does not silently truncate an expanding value"
# t5x-v5-expand.flat's first attribute is 32000 '  ' pairs; each extracts as
# '%b ' (~96KB), which overflowed the old 1*LBUF extraction buffer.  All 32000
# must survive.
"$omega" -x 1 "$fix/t5x-v5-expand.flat" "$tmp/ex" 2>/dev/null
nbsp=$(grep -o '%b ' "$tmp/ex" | wc -l)
if [ "$nbsp" -ge 32000 ]; then ok "extract preserves expanding value ($nbsp '%b ')"
else nok "extract truncated expanding value ($nbsp '%b ', want >=32000)"; fi

echo "# 9. RhostMUSH color (%c..) is decoded on import (rhost -> t5x)"
# r7h-color.flat has 24-bit FG #C88764 / BG #143C5A in a user attribute.
# rhost -> t5x must parse the %c codes into PUA; round-tripping back to rhost
# must reproduce them.  (Also exercises the rhost->t5x object-header fix: the
# converted t5x has to re-parse for the back-conversion to see the attribute.)
"$omega" -o tinymux -v 5 "$fix/r7h-color.flat" "$tmp/rc_t5x" >/dev/null 2>&1
"$omega" -o rhostmush "$tmp/rc_t5x" "$tmp/rc_back" >/dev/null 2>&1
rcolor=yes
for c in '%c<#C88764>' '%C<#143C5A>'; do
    grep -qaF "$c" "$tmp/rc_back" || rcolor=no
done
if [ "$rcolor" = yes ]; then ok "rhost 24-bit color survives rhost->t5x->rhost"
else nok "rhost color lost on rhost->t5x import"; fi

echo "# 10. t5x <-> TinyMUSH preserves Latin-1 text and color"
# t5x-v5-latin.flat has intense+red "Café" (UTF-8) in a user attribute.
# t5x -> tinymush -> t5x must keep the color (PUA) and the accented 'é'
# (the old ConvertT5XValue mapped every >=0x7F byte to '?').
"$omega" -o tinymush "$fix/t5x-v5-latin.flat" "$tmp/tm" >/dev/null 2>&1
"$omega" -o tinymux -v 5 "$tmp/tm" "$tmp/tm_back" >/dev/null 2>&1
# intense + FG-red PUA, "Caf", é (UTF-8), reset PUA -- exact round-trip.
want=$(printf '\357\224\201\357\230\201Caf\303\251\357\224\200')
if grep -qaF "$want" "$tmp/tm_back"; then ok "t5x->tinymush->t5x keeps Latin-1 + color"
else nok "t5x->tinymush lost Latin-1 or color"; fi

echo "# 11. PennMUSH color markup is decoded on import (penn -> t5x)"
# p6h-color.flat has 24-bit FG #C88764 markup (\x02c#C88764\x03) in an attribute.
# penn -> t5x must parse it to PUA; routing on to rhost must reproduce it.
"$omega" -o tinymux -v 5 "$fix/p6h-color.flat" "$tmp/pc_t5x" >/dev/null 2>&1
"$omega" -o rhostmush "$tmp/pc_t5x" "$tmp/pc_back" >/dev/null 2>&1
if grep -qaF '%c<#C88764>' "$tmp/pc_back"; then ok "penn 24-bit color survives penn->t5x"
else nok "penn color lost on penn->t5x import"; fi

echo "# 12. t5x -> PennMUSH -> t5x preserves color and Unicode"
# t5x-v5-latin.flat has intense+red "Café" in a user attr.  Out to Penn it
# becomes \x02ch\x03\x02cr\x03 markup; back in it must restore the same PUA, and
# 'é' must survive as UTF-8.
"$omega" -o pennmush "$fix/t5x-v5-latin.flat" "$tmp/pn" >/dev/null 2>&1
"$omega" -o tinymux -v 5 "$tmp/pn" "$tmp/pn_back" >/dev/null 2>&1
want=$(printf '\357\224\201\357\230\201Caf\303\251\357\224\200')
if grep -qaF "$want" "$tmp/pn_back"; then ok "t5x->penn->t5x keeps color + Unicode"
else nok "t5x->penn->t5x lost color or Unicode"; fi

echo "# 13. t5x <-> TinyMUSH preserves 24-bit color (binary)"
# t5x-v5-24bit.flat has 24-bit FG #C88764 / BG #143C5A.  Out to TinyMUSH it
# becomes \e[38;2;..]/\e[48;2;..] raw ANSI; back in, ConvertToUTF8 must parse
# those into 24-bit PUA.  Round-trip to rhost must reproduce the hex.
"$omega" -o tinymush "$fix/t5x-v5-24bit.flat" "$tmp/t6" >/dev/null 2>&1
grep -qaF '\e[38;2;200;135;100m' "$tmp/t6" && t6fg=ok || t6fg=no
"$omega" -o tinymux -v 5 "$tmp/t6" "$tmp/t6_back" >/dev/null 2>&1
"$omega" -o rhostmush "$tmp/t6_back" "$tmp/t6_r" >/dev/null 2>&1
if [ "$t6fg" = ok ] && grep -qaF '%c<#C88764>' "$tmp/t6_r" && grep -qaF '%C<#143C5A>' "$tmp/t6_r"
then ok "t5x->tinymush->t5x keeps 24-bit color"
else nok "t5x<->tinymush lost 24-bit color (fg-ansi=$t6fg)"; fi

echo "# 14. TinyMUSH 4 (named fields) is read as a TinyMUSH 3.2 game"
"$omega" "$fix/t6h-4.flat" "$tmp/t4" 2>"$tmp/t4err"
wantDetect "t6h-4.flat is written in the format of 3.2" "$tmp/t4" "3.2 or later"
"$omega" "$tmp/t4" "$tmp/t4b" >/dev/null 2>&1
same "t6h-4.flat, once converted, round-trips" "$tmp/t4" "$tmp/t4b"
# Flags by name, bits without a name, locks, escapes, owner and flags of an
# attribute.
t4=ok
for want in '+A258' '"2304:EFFECTS"' '(1|(!5))' '4194336' '268566529' \
    'a \e[1m\e[31mred\e[0m place.\r\nIt is \"strange\" \\ foggy.' \
    '5:0:first line\r\nsecond line' '1:36864:$rule:say Hi'; do
    grep -qaF -- "$want" "$tmp/t4" || { t4=no; echo "#   missing: $want"; }
done
if [ "$t4" = ok ]; then ok "t6h-4.flat keeps its flags, locks and texts"
else nok "t6h-4.flat lost something"; fi
if grep -q 'Left out.*Sshkeys' "$tmp/t4err"; then ok "t6h-4.flat: what 3.2 does not have is reported"
else nok "t6h-4.flat: nothing was reported"; fi
# A file that is cut or changed is refused; +END alone skips the checksum.
sed 's/Garden/Gardes/' "$fix/t6h-4.flat" >"$tmp/t4bad"
if "$omega" "$tmp/t4bad" "$tmp/t4c" >/dev/null 2>&1; then nok "t6h-4 with a wrong checksum should be refused"
else ok "t6h-4 with a wrong checksum is refused"; fi
sed 's/^+END .*/+END/' "$tmp/t4bad" >"$tmp/t4hand"
if [ "$(conv_ok "$tmp/t4c" "$tmp/t4hand")" = ok ]; then ok "t6h-4 changed by hand, with +END alone"
else nok "t6h-4 changed by hand was refused"; fi
# The number of objects is one more than the last one: it must fit in an int.
sed 's/^object 5$/object 2147483647/; s/^+END .*/+END/' "$fix/t6h-4.flat" >"$tmp/t4big"
if ! "$omega" "$tmp/t4big" "$tmp/t4c" >/dev/null 2>"$tmp/t4err" \
    && grep -q 'number of this object is not valid' "$tmp/t4err"
then ok "t6h-4 with an object number that is too large is refused"
else nok "t6h-4 with an object number that is too large should be refused"; fi

echo "# 15. created and modified times survive a conversion"
# The times of an object with attributes were lost: its attributes replaced
# them.
want="$(grep -ac '^created ' "$fix/p6h-new.flat") $(grep -ac '^modified ' "$fix/p6h-new.flat")"
"$omega" -o tinymux "$fix/p6h-new.flat" "$tmp/tt" >/dev/null 2>&1
n="$(grep -ac '^>218$' "$tmp/tt") $(grep -ac '^>219$' "$tmp/tt")"
if [ "$want" != "0 0" ] && [ "$n" = "$want" ]; then ok "penn->t5x keeps the times"
else nok "penn->t5x lost times ($n of $want)"; fi
"$omega" -o rhostmush "$fix/p6h-new.flat" "$tmp/tr" >/dev/null 2>&1
n="$(grep -ac '^>228$' "$tmp/tr") $(grep -ac '^>227$' "$tmp/tr")"
if [ "$want" != "0 0" ] && [ "$n" = "$want" ]; then ok "penn->rhost keeps the times"
else nok "penn->rhost lost times ($n of $want)"; fi
# Only TinyMUSH 3.2 has a created time.  Make it differ from the modified one.
sed '/^>218$/{n;s/.*/"Thu Jan 02 03:04:05 2003"/;}' "$fix/t5x-v5.flat" >"$tmp/t5t"
"$omega" -o tinymush -v 3.2 "$tmp/t5t" "$tmp/t32" >/dev/null 2>&1
"$omega" -o tinymux -v 5 "$tmp/t32" "$tmp/t5b" >/dev/null 2>&1
want=$(grep -ac '2003"$' "$tmp/t5t"); n=$(grep -ac '03:04:05 2003"$' "$tmp/t5b")
if [ "$want" -gt 0 ] && [ "$n" = "$want" ]; then ok "t5x->tinymush 3.2->t5x keeps the created time"
else nok "t5x->tinymush 3.2->t5x lost created times ($n of $want)"; fi
# Without -v the output is 3.1, which has no such field.
"$omega" -o tinymush "$tmp/t5t" "$tmp/t31" >/dev/null 2>&1
"$omega" "$tmp/t31" "$tmp/t31b" >/dev/null 2>&1
same "t5x->tinymush 3.1 can be read back" "$tmp/t31" "$tmp/t31b"

echo "# 16. PennMUSH locks and flags"
# p6h-locks.flat is written by hand: several flags on one attribute, a flag
# whose name has another one in it, and the forms of locks.
# wantLines(desc, file, line...): each line is in the file.
wantLines() {
    d=$1; f=$2; shift 2; miss=
    for want in "$@"; do
        tr '\001' '^' <"$f" | grep -qxF -- "$want" || miss="$miss [$want]"
    done
    if [ -z "$miss" ]; then ok "$d"; else nok "$d: missing$miss"; fi
}
for to in tinymux tinymush; do
    "$omega" -o $to "$fix/p6h-locks.flat" "$tmp/lk" 2>"$tmp/lkerr" >/dev/null
    wantLines "p6h-locks.flat -> $to keeps the locks" "$tmp/lk" \
        '"+(#3)"' '"(#0)&!(#0)"' '"(#0)|!(#0)"' '"NAME:*Bob Smith*"' \
        '"!((#1)&(#3))"' '"SEX:m*|COUNT:>5&(#3)"' '"CANGIVE/1 2"' '"@(#3)"' \
        '"$(#3)"'
    wantLines "p6h-locks.flat -> $to keeps the flags of attributes" "$tmp/lk" \
        '"^1:295168:$^bar$:say"' '"^1:256:$foo:say hi"' '"^1:6144:y"' '"z"' \
        '"^1:12:x"'
done
"$omega" -o rhostmush "$fix/p6h-locks.flat" "$tmp/lk" >/dev/null 2>&1
wantLines "p6h-locks.flat -> rhostmush keeps locks and flags" "$tmp/lk" \
    '((1|3)&(!2))' '(#0)&!(#0)' '!((#1)&(#3))' 'NAME:*Bob Smith*' \
    '^1:536871168:$^bar$:say' '^1:12:x'
"$omega" "$tmp/lk" "$tmp/lk2" >/dev/null 2>&1
same "p6h-locks.flat -> rhostmush can be read back" "$tmp/lk" "$tmp/lk2"
"$omega" -o tinymux "$fix/p6h-locks.flat" "$tmp/lk" >/dev/null 2>&1
wantLines "p6h-locks.flat -> tinymux keeps the default lock" "$tmp/lk" \
    '"((#1)|(#3))&!(#2)"'
# Type 1, no flags of a word which is only a part of another one.
n=$(sed -n '/^!2$/,/^>/p' "$tmp/lk" | sed -n '12,16p' | tr '\n' ' ')
if [ "$n" = "1 8192 0 8 0 " ]; then ok "GOING_TWICE, SPOTLIGHT and See_All_Things are not GOING, LIGHT and See_All"
else nok "flags of #2 are '$n'"; fi
n=0
for want in "'Receive' lock on #2" "'Zone' lock on #2" "'Interact' lock on #2"; do
    grep -qF "$want" "$tmp/lkerr" && n=$((n + 1))
done
if [ $n = 3 ]; then ok "locks that cannot be converted are reported"
else nok "locks that cannot be converted are reported ($n of 3)"; fi

echo "# 17. TinyMUX -> other family -> TinyMUX keeps locks, zone, password"
awk '/^!/{o=$0; n=0} {n++} o=="!2" && n==4 {$0="4"} /^<$/ && o=="!2" {
    print ">42\n\"((#1)|(#3))&!(#4)\"\n>5\n\"$SHA1$aaaa$bbbb=\"\n>6\n\"\357\230\201red\357\224\200\""} {print}' \
    "$fix/t5x-v5.flat" >"$tmp/z5"
for to in rhostmush pennmush; do
    "$omega" -o $to "$tmp/z5" "$tmp/zo" >/dev/null 2>&1
    "$omega" -o tinymux -v 5 "$tmp/zo" "$tmp/zb" >/dev/null 2>&1
    sed -n '/^!2$/,/^<$/p' "$tmp/zb" >"$tmp/z2"
    want=$(printf '"\357\230\201red\357\224\200"')
    wantLines "$to and back keeps lock, password and the end of a color" "$tmp/z2" \
        '"((#1)|(#3))&!(#4)"' '"$SHA1$aaaa$bbbb="' "$want"
    n=$(sed -n 4p "$tmp/z2")
    if [ "$n" = 4 ]; then ok "$to and back keeps the zone"; else nok "$to and back: the zone is '$n'"; fi
done
"$omega" -o rhostmush "$tmp/z5" "$tmp/zo" >/dev/null 2>&1
if sed -n '/^!2$/,/^<$/p' "$tmp/zo" | grep -qxF '$SHA1$aaaa$bbbb='
then ok "rhostmush gets the password as it is"; else nok "rhostmush gets another password"; fi
n=$(sed -n '/^!2$/,/^>/p' "$tmp/zo" | tail -3 | tr '\n' ' ')
case $n in "4 -1 >"*) ok "the list of zones for rhostmush ends with -1" ;;
    *) nok "the list of zones for rhostmush ends with '$n'" ;; esac

echo "# 18. TinyMUX 'latest' is 4, which 2.13 can load"
for want in "latest 4" "legacy 3" "legacyalt 2" "legacyaltalt 1"; do
    verBuild "$tmp/lt" "${want% *}" "$fix/t5x-v5.flat"
    got=$(verOf "$tmp/lt")
    if [ "$got" = "${want#* }" ]; then ok "-v $want"; else nok "-v $want: version '$got'"; fi
done

echo "# 19. --list runs"
if "$omega" --list >/dev/null 2>&1; then ok "omega --list"; else nok "omega --list"; fi

echo "# ---"
echo "# $pass passed, $fail failed"
[ "$fail" -eq 0 ]
