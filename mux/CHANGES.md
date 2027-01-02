---
title: TinyMUX 2.14 CHANGES
date: January 2027
author:
 - Brazil
---

Changes in TinyMUX 2.14 (relative to the 2.13 branch point).

# Changes in 2.14.0.14 (not released yet):

## Loading a Database

 - A flatfile with a text of more than about 65,000 characters no longer hangs
   `dbconvert` and the server.  The text is cut to the 32,767 characters that
   2.14 allows.
 - A text that was cut while a flatfile was loaded is stored with its end
   marker, and not cut inside a character.
 - `dbconvert` keeps what it can read from a damaged channel or mail file, says
   that the file is damaged, and exits with an error.  A damaged channel file
   stopped it, and a mail file that was cut short was loaded without a message.
 - `dbconvert` checks that all the files it needs are there before it replaces
   the game.  A missing mail file was ignored.
 - `dbconvert` exits with an error when it cannot write the whole channel or
   mail file.

## Crash

 - Money was written to the database only at a dump, which is once an hour by
   default.  A crash lost what had changed since, and a new player had none.
   Now it is written every 10 seconds.

## Security

 - With the JIT, a branch in a branch could run in a circle until the time limit,
   as in `if(strlen(get(me/x)),a,if(strlen(get(me/y)),b,c))`, or return
   `#-1 JIT POST-ENTRY FAIL`, as in `default(me/x,%q0)`.
 - `dynhelp()` with a long topic wrote past the end of a buffer.  Any player
   could crash the server with it.  So could `crecall()` with a long separator,
   on a channel with a history.
 - `sandbox()` with a list of allowed functions also allowed those that are
   disabled in the configuration, and those that a sandbox around it forbids.
 - `sandbox()` also took functions away from locks and global functions of other
   players.  With `hasflag()` blocked, a lock could let the wrong player pass.
 - `posn()` with an empty pattern counted up to its number, for example
   `posn(,abc,4000000000)`, and hung the server.
 - `decode64()`, `url_unescape()`, `garble()` and Lua could make text that is not
   valid, and the list functions never ended on it.  Any player could hang the
   server.  Such bytes now become the character U+FFFD, and control characters
   are removed.

 - A Lua script could change the functions that the scripts of all other players
   use, and its own code then ran with the rights of those players.  Now every
   run has its own globals.  They are gone when it ends, so a script can no
   longer keep a value in a global variable: use an attribute.
 - A Lua script could hang the server.  `pcall()`, `xpcall()`, `__close`, and
   coroutines caught the error for too many instructions and went on, and
   `table.move()`, `table.insert()`, `string.rep()`, and patterns did not count.
   The script now ends, whatever it does.  A script that is run by a script
   shares its limit, and `__gc` is refused.
 - A Lua script could fill the memory that all scripts share, and no script
   worked until the next restart.
 - A command can have 100 named registers at a time.  There was no limit, and
   every command in the queue has its own, so one player could use up the
   memory of the computer.  The setting is `max_named_qregs`.  `unsetq()` also
   clears registers with names.
 - Strings from `json_query()` are valid text.  A part of a `\ud83d\ude00` pair
   could hang the server, and control characters got through.
 - `printf()` with a character of more than one byte after the percent sign read
   past the end of its format.

## Channel and mail modules

 - `comsys_mod` and `mail_mod` do and say the same as the built-in channels and
   mail.  They differed in many places.
   - Mail was cut at 8,000 characters.
   - `--` lost the message with `mail_mod`, and could crash the server.
   - Channels ignored `@speechmod`, `@saystring`, `@comjoin`, `@comleave`,
     `@comon` and `@comoff`, and objects did not hear them.
   - Players could not see the channel history.
   - `@clist` ignored wildcards and descriptions, and the `who` of a channel
     ignored titles and hidden players.
 - Renaming mail folder 1 no longer removes the name of folder 11.
 - `cwho()` returned only the first player.  It returns all of them again, the
   newest arrival first.
 - Somebody who is on a private channel can use `crecall()`, `cstatus()`,
   `cusers()`, and the like for it.  The answer was #-1 CHANNEL NOT FOUND.
 - `chanusers()`, `chanuser()`, `cstatus()`, and `cflags()` do not show hidden
   players to others, as the `who` of a channel does not.
 - A channel whose object is being destroyed showed `#-1 BAD EXECUTOR` in place
   of what was said.
 - ``MOGRIFY`NOBUFFER`` no longer takes the channel object away from the channel.
 - Update the modules together with the server.  The old ones are not loaded.

## Restart

 - After a crash, a connection whose player is not in the database no longer
   stops the new server.  The connection is closed.

## As in 2.13 again

 - With the JIT, braces directly in square brackets stayed in a branch:
   `if(strlen(x),[{a b}])` returned `{a b}`.
 - A `[` without its `]`, in braces, broke the function call around the braces:
   `[strcat(a,{[},b)]`.
 - The arguments of a function are evaluated also when their number is wrong.
   With the JIT this already happened at times.
 - The record number of players counts everybody who is connected.  It counted
   the connections of one player.
 - The `logout_cmd_alias` setting works.  It was refused.
 - The `who` of a channel shows the newest arrival first.
 - There are blank lines around "You have no mail", and `@list process` shows
   the process ID.
 - `max_preauth_sitecons`, the number of connections from one address which may
   wait at the login screen, is 10 by default.  It was 2.

## Pueblo

 - Players with the HTML and ANSI flags saw tags as text, because the tags were
   escaped.  This works as in 2.13 again.

## Full disk

 - An attribute that was new while the disk was full was lost at the next start,
   also when it was set again after the disk had space.  Now it cannot be made
   until its name can be saved.
 - Changes to objects, channels and mail that were made while the disk was full
   were lost at the next start: owners, powers, flags, parents, links, new
   channels, new messages.  Now the server tries to save them every 10 seconds,
   and before a `@dump`, a `@shutdown` and a `@restart`.
 - Attributes, too, are tried again every 10 seconds.  The server waited for
   the next change.
 - Wizards are told when the database cannot be written, and when it can be
   written again.

## Network

 - On Windows, two servers could share one port.  The second one now stops with
   an error.
 - A client keeps GMCP and its character set after a `@restart`.  GMCP stopped,
   and UTF-8 was lost at the next `@set me=!ascii` or `LOGOUT`.
 - `@restart` is refused when `bin/netmux` cannot be run.  The game went down.

## Restart after a crash

 - Players stay connected when the game crashes and starts again, as in 2.13.
   They were disconnected.  As before, TLS and WebSocket connections are closed.
   Players are told of the crash and of the end of the restart.
 - "Restart finished" is sent at once, also when nothing else happens.

## Email

 - `@email` connects to `mail_server`, and sends the subject.  It connected to
   the host in `mail_ehlo` instead, and the subject was replaced by the name of
   the mail server.
 - `@email` waits while another email is on its way, as in 2.12.  It was
   refused, so a `@dolist` sent only the first one.

## Functions

 - With the JIT, `r()` returned the value of a `setq()` in a branch that did not
   run: `[setq(1,a)][if(0,setq(1,b))][r(1)]` returned `b`.
 - With the JIT, `lua()` worked only once in a loop: `iter(a b,lua(me/x))`
   returned an error for `b`.
 - `sortkey()` of a long list took 750 MB, and the server kept them.  Now it
   takes what the keys need, and sorting with type `u` or `c` does too.
 - `sort()` and the like put `nan` first.  One `nan` in the list left the other
   numbers unsorted.  The `median()` of a list with a `nan` is `nan`.
 - `while()` with the same text on two objects looked only at the first one.
 - `convtime()` knows daylight saving time again.  EDT, MDT, and PDT were taken
   for EST, MST, and PST, and EET for EST.  A week 53 is refused in a year that
   has none.
 - `json_query()` uses its path also for `keys` and `values`.  `json(array)` and
   `json(object)` keep a string with a space in one piece, and `json(number)`
   accepts only numbers.
 - `%c` in `printf()` takes the first visible character, with its color.  For a
   colored text it returned nothing.
 - Lua programs, and what they read and return, can have 32,767 characters.
   They were cut at 8,000.
 - `iter()` with more than 4 arguments is an error again, also with the JIT.
 - A very large number means all of it, and no longer wraps around to a small
   one, also in `index()`, `ldelete()`, `replace()`, `insert()`, `space()`,
   `round()`, `wrap()`, and the widths of `table()` and `columns()`.
   `index(a|b|c,|,4294967298,1)` returned `b` (#2329).
 - `lnum()` can count beyond 2,147,483,647.
 - The space after a comma stays in text.  `I like foo(a, b)` came out as
   `I like foo(a,b)`, and `ucstr(a, b)` as `A,B`.
 - `table()` starts its padding with the first character after every entry, as
   the help says and as 2.13 does.
 - Braces with a space beside them are removed, as in `if(1, {x y} )`, and so
   are braces around a condition: with the JIT, `if({0},a,b)` returned `a`.
 - With the JIT, `candbool()` and `corbool()` took a word or a dbref for false.
 - With the JIT, text after a space was run as a function:
   `if(1, x add(1,2))` returned `x 3` and not `x add(1,2)`.
 - As in 2.12 and 2.13, an argument that is only a space is empty:
   `strcat(a, ,b)` returns `ab`.  Use `%b` for a space.
 - As in 2.12 and 2.13, `before()`, `after()`, and `pos()` do not find an empty
   pattern.  `before(a b,)` returns `a b`, and `pos(,abc)` returns #-1.
 - `url_escape()` no longer puts the internal codes for color into the result.
   `caplist()`, `soundex()`, `soundlike()`, `strdistance()`, `isalpha()`,
   `isdigit()`, and `isalnum()` ignore color.
 - An attribute that holds only an `iter()` with a space or a longer text as its
   delimiter, such as `iter(a b,##, ,-)`, returned random characters or
   nothing with the JIT.
 - As in 2.12 and 2.13, braces protect text in `if()`, `switch()`, `iter()`, and
   other functions that evaluate their arguments themselves.  They are removed
   wherever they stand, so `if(1,{x y} z)` returns `x y z`, and a function name
   in them is text: `if(1,{add(1,2)})` returns `add(1,2)`.  Use square brackets
   for a call, `{[add(1,2)]}`.
 - As in 2.12 and 2.13, the arguments of `if()`, `switch()`, `iter()`, and other
   functions that evaluate their arguments themselves lose two layers of
   backslashes, also in square brackets: `if(1,\[a\])` returns `a`, and
   `if(1,\\\[a\\\])` returns `[a]`.  The JIT removed only one layer, so the answer
   depended on how the text was run.
 - A `[` or `{` that nothing closes is text, as in 2.12 and 2.13.  `a[b` became
   `ab`, and `a{b` became `a{b}`.
 - Where a last argument keeps its commas, only its start can be a function call,
   as in 2.12 and 2.13: `ucstr(a,add(1,2))` returns `A,ADD(1,2)`.
 - As in 2.12 and 2.13, and as the help says, `##` and `#@` mean the outermost
   loop, and `#$` the outermost switch, of the text that they are written in.
   `iter(a b,iter(c d,##))` returns `a a b b`.  Use `itext()` and `inum()` for
   an inner loop.  An attribute that `u()` evaluates is a text of its own.  The
   value of `##` is still not evaluated.
 - `search(eval=\[eq(money(##),1)\])` and the like find objects again.  `##` was
   empty there.
 - Outside of a loop or a switch, `##`, `#@`, and `#$` are text.  They were
   removed.

## Commands

 - `route()`, `@walk`, and `@patrol` also find a route that leaves its zone and
   comes back.  They notice when an exit is teleported to another room, and when
   a room gets or loses a parent.
 - They need far less memory: 126 MB for 1,600 rooms before, and about 1 MB now.
 - `@walk`, `@patrol`, and the NAVIGABLE flag are in the help.
 - `##`, `#@`, and `#$` have their values in commands that are run later by
   `@wait`, `@if`, `@break`, `@assert`, and `@force`.  They were empty there:
   `@dolist a b=@wait 1=think ##` showed two empty lines.
 - Windows: `@log` lost its line when another program had the file open at that
   moment, for example a backup.

## Converters

 - Omega keeps the locks of a PennMUSH game.  All of them were lost without a
   warning.  `#FALSE`, which nobody passes, stays closed, and a lock that
   cannot be converted is reported.
 - Omega keeps the flags of a PennMUSH attribute that has more than one, such as
   `wizard mortal_dark`.  `no_command` and `no_inherit` arrive as what they are,
   and an object is no longer `GOING` because of `GOING_TWICE`.
 - Omega writes the parentheses in the locks of a PennMUSH game, and the default
   lock.
 - From TinyMUX to RhostMUSH, players can log in with their passwords, the list
   of zones has its end, and attributes keep `regexp`.  From RhostMUSH, objects
   keep their zone.  From PennMUSH to RhostMUSH, the file was not valid.
 - A color that ends at the end of the text keeps its end.


# Changes in 2.14.0.13 (2027-JAN-01):

This build ends connections the way 2.12 did, and fixes a memory error at the
login screen.  Softcode can recurse as deeply as in 2.13 again.

## Security

 - **An unknown command at the login screen no longer writes outside a
   buffer.**  Anyone who could reach the port could make the server write a
   zero there, without logging in.  In 2.13, this changed the time at which
   somebody else had connected (#2227).
 - **`@boot`, `@toad` and timeouts also work on a client that does not read.**
   Such a client stayed connected for as long as it liked, and its queued
   commands went on running.  Now the player is gone at once, and the last
   output has two seconds to get out.

## Connections

 - When a connection ends, the commands that it sent and that have not run yet
   are dropped.  2.14.0.12 ran them when the client had closed the connection.
 - When a client does not read, the oldest text is dropped first, not the
   newest.
 - Players see the last text before the server closes their connection, such as
   `quit.txt` and the message of `@boot`.
 - Players are told when a restart has finished.
 - `@boot/port` works for a connection at the login screen.
 - `LOGOUT` keeps the commands that the client sent after it, and what is known
   about the client, such as the size of its window.  At the login screen, or
   from a forbidden site, `LOGOUT` closes the connection.
 - The reason for a disconnect is Netfailure when the client or the network
   ended the connection.

## Softcode

 - Recursion is limited by the stack that it uses, and by
   `function_recursion_limit`.  A fixed limit stopped it at about 100 levels,
   and left out the rest of the result without an error.
 - `function_recursion_limit` defaults to 750 instead of 500.  2.14 counts a
   call before its arguments, so it needs the larger number to allow about 250
   levels of `u()`, as 2.13 does.
 - `doing()`, `host()` and `siteinfo()` read the newest connection of a player.

## Commands

 - A command removed by `@delcommand` is released the way it was allocated.

# Changes in 2.14.0.12 (2027-JAN-01):

This build has the security fixes of 2.13.0.17, and the fixes for lost data
that 2.14 still needed.  It also fixes memory errors in the JIT, and reads the
flatfile of TinyMUSH 4.

Eddy Beaupré of the TinyMUSH project found and first fixed the two security
problems shared with 2.13, and wrote several of the other changes below.

## Security

 - **A player without any privileges could stop the server on x86-64.**  A
   random-number function computed the size of its range in 32 bits, and the
   widest range overflowed to zero.
 - **The links to an object are released when it is destroyed.**  Tables
   outside the database kept its dbref.  When the dbref was used again, the
   owner of the new object could supply softcode that ran with the privileges
   of the old one.
 - **The compiled `cat()`, `lnum()` and `lpos()` stay inside their buffers.**
   With `--enable-jit`, a long result overwrote the results next to it, and
   `lpos()` of a long string might not end.  `make test-softlib` now runs the
   functions of the JIT library under AddressSanitizer.

## Lost Data

 - `dbconvert -k` only checks a flatfile, but it replaced the database of the
   game with it.  `dbconvert -u` did the same when it was given `-i`.
 - `@dump/flatfile` keeps the previous file until the new one is complete.
 - `@restart` is cancelled when `restart.db` cannot be written.
 - Mail that arrives in the same second as the player is created is no longer
   hidden.
 - Commands that arrive together with the end of a connection are run.  On
   Windows they can still be lost.
 - The database is closed completely at shutdown.  One statement was left open.

## Softcode

 - Numbers, truth values, counts and lists of positions ignore color.
 - `rand()` and `die()` work with arguments over 32 bits, and counts past 2^32
   no longer wrap (#2329).
 - `printf()` no longer cuts values that are longer than the width.
 - The JIT handles `switch()` patterns that start with `<` or `>`.
 - An unterminated function call gives a diagnostic, and text is emitted as
   typed (#2323).
 - `timefmt()` rejects seconds that it cannot read, and a fraction whose
   digits are all 0 has no `.` (#2330).
 - Graphemes follow UAX #29 on every route (#2283), and the collation handles
   more contractions.
 - Function names are resolved once, and the body of a loop is parsed once,
   instead of for every call (#2327, #2335).

## Commands and Channels

 - `addcom` joins again through an alias that the player already has, and
   `@cboot` drops the victim's aliases for the channel (#2295).
 - `page/noeval` honors the switch when there is no `=` (#2310).
 - An alias for a channel is saved when the channel's name is typed in another
   case.
 - `whisper` to an ambiguous name no longer reads before the first object, and
   `@delcommand` of one attribute leaves no alias that points to freed memory.

## Network and Modules

 - A damaged or lost byte on the pipe of the stubslave no longer wedges the
   server (#2238, #2244).
 - Telnet COPY lengths for UTF-8 are read as unsigned (#2298).

## Converters

 - Omega reads the flatfile of TinyMUSH 4, and keeps the created and modified
   times of objects.
 - The current password format of PennMUSH is accepted (#2292).

## Building and Packages

 - The Windows patches are now made with graft.  One patch updates from either
   of the last two builds, and it refuses files that were changed.
 - The Unix packages build without the autotools.
 - Windows takes PCRE2 from vcpkg (#2212).
 - There is a static build, with the modules linked in, and 32-bit hosts work.
 - `make test-server` runs checks against a live server.

# Changes in 2.14.0.11 (2026-AUG-07):

A performance cycle, and a narrow one on purpose: ninety-odd changes since
2.14.0.10, almost all of them either measuring the server or making a measured
thing faster.  Very little new surface.

The shape of the cycle was set by a decision to measure before optimising.
A live-server profile harness was built first, and it repeatedly contradicted
what the work would otherwise have targeted — a `$`-command automaton was
scoped and then dropped when the profile put dispatch at 0.48% of a real
workload, and two of the JIT's headline improvements turned out to be
recovering costs the JIT itself introduced rather than beating the
interpreter.  Several entries below exist because a measurement disagreed
with an assumption.

Worth stating plainly: this cycle also contains a revert and a reapply of the
same two commits.  A tree with most of its dependency records missing
under-rebuilt a layout header, producing a nested-Lua crash that looked like a
real defect, was diagnosed as one across a full day, and was reverted from
master before a clean build showed master had been healthy throughout.  The
mechanism is filed, along with the observation that finally broke it — a
second box reporting green on the same commit and the same architecture.  No
release carried the bad state.

## Algorithmic Complexity

 - **`scramble()` was O(n^2)**, occupying the server for roughly 19s at LBUF
   length from a single `CA_PUBLIC` call.  Now linear.
 - **`shuffle()` was O(n^2) in word count**, ~3.4s of occupancy at LBUF
   length; the sibling of the above, found by the same sweep.  A
   complexity-class guard in `tests/growth` now covers both, and the clamp
   that bounds it has a comment saying what it actually guards.
 - **`iter()` accumulated output quadratically.**  The compiled route paid a
   fresh walk from the head of the list per element, so the JIT was 65x
   *slower* than no JIT at 2000 elements.  With a pinned accumulation buffer
   and cursor-based extraction, the compiled route now beats the
   interpreter at every size measured.
 - **`$`-command dispatch scanned the whole attribute cache** to collect
   pending attribute numbers; it now walks the pinned list, which holds
   exactly the dirty and tombstoned entries.
 - **The per-object attribute-number list is cached**, removing a SQLite
   query from the attribute path.
 - **Name resolution is indexed per container.**  `match_list()` compared
   against every object in scope and could not stop early, which put name
   resolution at 66-75% of the attribute phases.  An exact-name index makes
   lookup-by-name meet lookup-by-dbref.  The index is a filter, not the
   decider: every candidate is still confirmed by the real comparison.

## JIT / DBT Engine

 - **The translated-block cache holds several programs instead of one**
   (#2129).  Every program switch used to reset the DBT and re-translate —
   a fixed +22..76us per command that no single-expression benchmark could
   see, and real command streams are nothing but switches.  Each cached
   program now materializes into its own 16KB guest code slot (its
   blob-call JALs re-aimed by the placement delta; everything else in the
   generated code is already position-free), so the PC-keyed block cache
   retains all resident programs at once.  Alternating workloads run
   2-2.8x faster on the measured box; `jit_code_slots 1` restores the old
   behaviour for A/B measurement.
 - **Slot admission resists cold storms** (from the #2139 review).  The
   initial strict-LRU claim helped working sets up to the slot count and
   then cliffed: round-robin one past it evicted the entry needed next on
   every evaluation, measured ~8% WORSE than the old reset.  Slot 0 is now
   a probation lane — first-touch programs run there and cannot displace a
   hot resident — so an oversized set is never worse than the old reset at
   any size measured (1.6x faster at one past capacity, converging to the
   old cost from below at 32) and the hot working set keeps its
   translations through a cold storm (measured 2x on an 80/20 skew).
   `slot_evict` counts protected displacements (the raise-the-slot-count
   signal); `slot_churn0` counts probation churn (expected, not actionable).
 - **A declined shape never touches SQLite again** (#2130).  `jit_eval`
   fetched and fully deserialized a compiled program in order to read four
   integers and decline it (`bail_noop`) — ~19.4us per evaluation of pure
   waste for `get`/`v`/`u`-shaped expressions once they fell out of the
   memory cache.  The verdict is a pure function of the code, so it is now
   memoized by cache key and refused before any cache machinery runs
   (`noop_memo` counts these).
 - **The in-memory compiled-program cache no longer cliffs at 256**
   (#2130).  One expression past the old fixed capacity took the hit rate
   from 99.9% to 0.16% and wall +56%, because round-robin is an LRU's worst
   case.  Capacity is now `jit_compile_cache_max` (default 2048, covering
   the ~1500 distinct programs a live-workload profile measured), runtime
   `@admin`-settable.
 - **Integers cross the tier-2 boundary as integers** (#2132).  The string
   calling convention marshalled every argument as decimal text, so the
   compiled ITER loop paid six integer<->string conversions per element —
   digit-proportional loops, executed under DBT expansion, on numbers
   (byte cursors, accumulated lengths) whose digit counts grow with the
   list.  That was both the bulk of per-element cost and the dominant
   residual superlinearity.  A new integer-register tier-2 call shape
   (`HIR_CALL_T2I`) and int-native blob entrypoints (`rv64_split_step`,
   one call per element instead of two; `rv64_append_i`) remove all six.
   Measured (macOS arm64 / Linux x86-64): per-element cost drops ~4-6x
   on the compiled path, from losing to the interpreter at large N to
   **0.17-0.21x** of interp cost — and the digit-proportional climb is
   largely closed.  A smaller residual slope remains and belongs to the
   source generator, not the loop: `lnum` renders each number through
   `sitoa`, so its cost per element is affine in digit count (#2156,
   measured on the bare generator — subtracting it leaves the loop flat
   to within noise).  The compiled generator's digit term is ~10x the
   interpreter's, so the slope is visible on the JIT route and invisible
   on the AST one.  MAP, FILTER and FOLD followed in the same cycle
   (#2152/#2153): each arm gates on the integer trio
   (`SPLIT_STEP`/`APPEND_I`/`BYTELEN_I` — the last kills the CARGS-fit
   guard's per-element decimal round-trip) and declines to its generic
   ECALL fallback on an older blob.  Measured against the interpreter
   with live u-inlined bodies: map 1.7x, filter up to 1.9x, fold
   3.5-3.7x faster.
 - **`map()` and `filter()` have JIT lowerings**, composed from the `iter()`
   loop and the `u()` inline rather than written fresh.
 - **The `u()`-inline permission branch had its arms reversed since it was
   written**, so permitted calls took the ECALL fallback and the inline arm
   only ever ran for denied ones.  Corrected; corpus coverage for the denied
   path on every route was absent and is now present.
 - **A traced attribute no longer inlines.**  `AF_TRACE` is honoured at the
   compile-time gate, so a trace cannot silently vanish on the compiled route.
 - **The JIT declines to run a compiled program that does no work.**  When a
   lowering is a single host ECALL with nothing computed around it, running it
   makes the same host call the interpreter would, plus guest entry and exit.
   `get`, `v`, `u` and most attribute accessors have that shape.
 - **The string pool holds one LBUF of constants** (was 12KB against a 32KB
   LBUF), so an expression with large pooled constants no longer falls back.
 - **The persisted code cache invalidates on any tier 1 change.**  The version
   stamp covered only one translation unit, so a codegen change elsewhere left
   the key unmoved and the cache served the previous build's output.
 - **Integer spill slots moved inside the stack frame**, and LICM no longer
   uses reverse-postorder intervals for loop membership.
 - **Compile bails now name the ceiling that caused them**, with high-water
   marks for what was wanted, so "the JIT declined" can be read as "declined
   because it ran out of X, and the largest thing it compiled was Y."

## Measurement and Test Infrastructure

 - **A live-server profile harness** (`tests/profile`) measures phases from
   outside the server, which is what makes 2.13-vs-2.14 comparison possible.
   It runs on Windows as well.
 - **A committed Linux-x86_64 `rvbench` baseline**, and growth guards for the
   new lowerings.
 - **The CPU-budget scenario sizes its expensive expression at runtime.**  It
   had a constant tuned to a tree that has since become ~13x faster, so it
   completed inside the budget, no abort was emitted, and the case sat failing
   unnoticed — `test-scenario` is opt-in.  It now calibrates against the box
   it is running on, reports the size it chose, and skips loudly rather than
   passing when no size in range can exercise the abort.
 - **The exact-name index has live-server coverage** for the one branch smoke
   cannot reach: with reality levels configured to hide an object, a query
   that exactly names the hidden one must still find a visible partial match.
   That branch is invisible at the shipped defaults, where `IsReal` is always
   true and the fast path and the walk cannot disagree.
 - Corpus coverage added ahead of the lowerings for `map()` and `filter()`,
   both of which had none.

## Networking

 - **`TCP_NODELAY` is now set on accepted client sockets in every engine**
   (#2194).  The IOCP engine set it; epoll, kqueue, select and wselect did
   not, so the same server ran client sockets with Nagle enabled on POSIX and
   disabled on Windows.  Output is already coalesced per flush, so this does
   not meaningfully change packet count for request/response traffic — it
   stops the kernel from holding a flush the server has already decided to
   send until the peer ACKs the previous one.  That is what made a burst of
   separate flushes — trigger spam, `@dolist` output, channel traffic —
   dribble in at delayed-ACK cadence on a remote link instead of arriving
   together.  For the record this is not a regression: pre-GANL `bsd.cpp`
   never set it either, back through 2.13.  It is a decision the epoll
   engine's commented-out `// Optional: Set TCP_NODELAY?` shows was raised
   and then never made.
 - The engine harness asserts it per engine on the **real accept path**.
   `adoptConnection` bypasses accept, which is exactly why every existing
   POSIX scenario was blind to the difference.
 - **Every classic telnet connect waited a hardcoded 500ms in total silence**
   before the server sent its first byte (#2193).  Measured over 30 connects
   to an idle server: min 500.6ms, p50 501.0ms, max 504.5ms — the
   distribution is the grace window itself.  Base command latency on the same
   setup is ~51µs, so the connect wait was four orders of magnitude above
   every other latency in the server.
 - The window exists so telnet negotiation bytes cannot corrupt a WebSocket
   handshake (#1074), and the incentives are inverted: a WebSocket or TLS
   client speaks first and is served immediately, while the classic MUD
   client — which waits for the server to speak, and is the primary audience
   — is the only kind that always pays the full window.
 - It is now `proto_detect_window`, in milliseconds, **default 500**, so
   nothing changes for a site that does not touch it.  **0 disables
   detection**: the banner goes out at accept, as it does in 2.13.  That is
   the right setting for a port that never serves WebSocket, which has
   nothing to detect and no reason to wait.
 - On why the default stays at 500 rather than being shaved: the window is
   **not** covering a round trip.  A WebSocket client's `GET` rides directly
   behind the handshake's final ACK, so the healthy case needs ~0ms no matter
   how distant the client.  What the window has to survive is that first
   packet being *lost*, where the retransmit arrives on an RTO that Linux
   floors at 200ms.  500 covers one such retransmit with headroom.  100 would
   sit in the dead zone — past every healthy client, short of every
   retransmit — and would break real WebSocket handshakes intermittently on a
   lossy link.  A slow banner is a much better failure than that.
 - The value was a literal in two places (the age-out sweep and the main-loop
   timeout clamp) with nothing tying them together, so they could drift and
   the clamp would silently stop bounding the sweep.  One accessor now.
 - `tests/scenario/proto_detect.py` asserts all of it against a live server:
   that a silent client waits, that a talking client does not, that 0 serves
   a silent client at accept, and that setting it back restores the wait.
   The last two also cover the #1222 hazard — `proto_detect_window` is read
   from the driver basket, so a runtime `@admin` that failed to re-pull it
   would report success and change nothing until restart.

## Reliability and Restart

 - **Every `@restart` leaked a whole helper generation** (#2192).  The old
   stubslave survived *alive forever*, the old slave became a permanent
   zombie, and the parent's end of the old socketpair was carried into the new
   process image.  It accumulated: a deployment restarted three times ran
   three live orphan stubslaves, three zombie slaves and three dead fds,
   indefinitely.  Observed on a long-running 2.14 deployment with an orphan
   5.5 days and two execs old.
 - The cause is that `do_restart()` runs inside engine.so, where
   `final_stubslave()` is a deliberate no-op whose contract is "the driver
   handles this after engine shutdown" — but `do_restart()` never returns to
   the driver, it `execl()`s in place, so the teardown it defers to is
   unreachable on the restart path.  A `strace` of the stubslave across a full
   `@restart` shows **zero syscalls**: it is never told anything.
 - Two independent defects had to be fixed, and each one alone still leaks.
   The parent's channel fd is now `FD_CLOEXEC`, so the exec itself closes it
   and the old stubslave exits through the EOF path it already had — this is
   what GANL's own helper spawn has always done, and the stubslave path was
   simply never brought under the same rule.  And helpers that exit during
   teardown are now reaped at startup: they are inherited across `execve`, the
   reap is SIGCHLD-driven, and in steady state no child ever exits — so with
   nothing to trigger it, the zombie was permanent.
 - Measured across three restarts: before, 3 live orphans + 3 zombies + 3
   leaked fds; with `FD_CLOEXEC` alone, 6 zombies; with both, one stubslave
   and one slave, no zombies, flat fd count.
 - Introduced by the 2026-03 component split that created engine.so; **2.13 is
   unaffected**.  #386 reported the identical symptom in 2007 and was fixed
   then — the modular split reintroduced it, which is why
   `tests/scenario/restart_helpers.py` now asserts it rather than leaving it
   to the next person to rediscover.
 - **`@restart` also discarded the `-p` and `-e` command-line values**
   (#2199).  `do_restart()` rebuilds its `execl` argv from
   `mudconf.pid_file` and `mudconf.log_dir`, and those two fields were read
   in three places and **written in none** — there is no config directive for
   either, and both are set only from the command line, which the driver
   owns.  So a site running `netmux -p /var/run/mux/netmux.pid` had its
   pidfile silently revert to the default in the working directory after the
   first restart, and the log directory went the same way.  The pid inside
   the stale file stays correct — `execve` preserves it — so this failed
   quietly until something else moved.
 - The driver now hands both paths to the engine at bridge init, the same way
   the version strings have been handed over since #817.  The restart argv is
   also built dynamically now and omits an option it has no value for: `-p`
   and `-e` are both `CLI_REQUIRED`, so a bare flag made the successor log
   "Option 'x' requires an argument" on every restart.
 - Found while reproducing the helper leak above; the two failure modes
   stacked, so a restart both leaked helpers and forgot where its pidfile
   went.

## Clients

 - **`client/tf` displayed every GA-terminated prompt about 250ms late**
   (#2195).  The telnet FSM had no handling for `IAC GA` or `IAC EOR` — both
   fell into the state machine's `default` arm and were discarded — so a
   prompt with no trailing newline sat in the partial-line buffer until a
   timer guessed at it.  TinyMUX's `@program` prompt is exactly that shape:
   `">"` followed by `IAC GA`.  `GA` exists precisely so a client does not
   have to guess; the prompt now goes up the moment it arrives, by the same
   path as before.  Measured against a server sending `IAC GA`: **251ms
   before, 0ms after**.  The timer stays as the fallback for servers that
   terminate prompts with nothing at all.
 - Worth its own line because of the scale: end-to-end client latency is
   otherwise 0.50ms median keystroke-to-render, so this one quarter-second
   was by far the largest client-side delay, and it landed on the
   interactive `@program` flow where prompt responsiveness matters most.
 - **`client/tf` now sets `TCP_NODELAY`** (#2196), the client companion to
   the server-side fix above.  A single typed command was never affected —
   one command is one `write()` — but a trigger, a multi-command macro or a
   scripted burst issues several small writes in one pass, and Nagle made
   each wait on the ACK of the one before it.
 - **The remaining four native clients now set it as well** (#2204 — #2205
   console and win32gui, #2206 Titan Android, #2207 Titan iOS).  A survey
   after #2196 found `TCP_NODELAY` mentioned in exactly one file across all
   of `client/`, so every other client still ran its session socket with
   Nagle enabled.  The two mobile clients are simultaneously the ones it
   costs most — high-RTT, lossy, radio-scheduled links — and the ones whose
   platforms make it worst: Java's `Socket` and Network.framework's
   `NWProtocolTCP.Options` both default the option to *false*, so nothing
   was overriding it.
 - This one was verified on the wire rather than by inspection.  Five small
   writes issued in one pass, captured against a remote server: before the
   fix the client put **two** segments on the link — the first 2 bytes, then
   the remaining 8 coalesced and withheld until the ACK — and after it,
   **five**, all departing within 0.1ms.  The identical burst over loopback
   shows no difference whatsoever, which is precisely why it had to be
   measured against a real link: there the ACK returns faster than the next
   write is issued, so Nagle never engages and the bug is invisible.

## Notes

 - `docs/survey-perf-pass-2026-08.md` records the pass, including the
   measurements that contradicted the plan and the instrument fields that are
   deliberately unused because they do not measure what their names suggest.

# Changes in 2.14.0.10 (2026-AUG-02):

By a wide margin the largest cycle in the 2.14 series: 534 pull requests
merged over nineteen days, touching 567 files for roughly 93,000 added and
25,000 removed lines.  For comparison, 2.14.0.9 collected 27 merged changes
over a month.

That volume has a cost, and it is worth stating plainly.  A TinyMUX alpha
has historically been closer to a late beta in practice — the qualifier
understated the tree.  2.14 is not that.  A great deal has been packed in,
and the result carries the churn to match; it may take through 2.15 or 2.16
for the code to settle back into this project's usual register.  The
`ALPHA` on this build is meant literally.

Eight threads dominate it.  Server messages become translatable, with
Spanish and Korean catalogues and a `language` directive.  Lua gains a
compiled execution path and is turned on by default.  The softcode JIT's
eval-bracket guard is lifted and the compiled route becomes the default for
bracketed expressions.  A systematic audit sweep runs the codebase in
numbered passes 1 through 15, closing several hundred filed defects.  A new
set of front-door defenses bounds what an unauthenticated connection can
cost the server.  Multi-column output moves onto a shared table layer that
is safe for color and non-Latin scripts.  A 2.13/2.14 parser parity
harness is built, then used to find and fix real divergences in expression
evaluation.  And password storage moves to a standard, key-stretched
format that is the same on every platform.

Two configuration defaults change in this release — `jit_eval_brackets` and
`lua_jit` are both on now — one user-visible parser behaviour is restored
to 2.13's, and newly written passwords change format.  Those are called out
in their sections below.

## Parser and Expression Evaluation

 - **List builtins no longer zero 128-256 KB of pointers per call** (#2145).
   `std::vector<T>(n)` value-initializes, so `vadd(1 2 3,4 5 6)` memset a
   quarter-megabyte of pointer table to hold six of them — ~85% of the
   function's cost on x86-64, and 4x worse since #1990 grew LBUF_SIZE.
   `list2arr` writes only what it returns and callers read only that far,
   so the tables are now uninitialized RAII allocations.  Measured wins
   (x86-64): `last`/`lrest` with multi-char delimiters 23x/18x, `choose`
   18x, `vadd` 12x, `ledit` 9x.  Also converted for uniformity:
   `setunion`/`setinter`/`setdiff` (the issue's table said `sortkey`,
   which was already right-sized) — though their identical memsets
   measured near-free on both architectures before the change, which is
   unexplained and tracked separately.
 - **The builtin argument contract is becoming non-destructive** (#2136,
   incremental).  Builtins have always been allowed to tokenize their
   arguments in place — `split_token` NULs every separator in the caller's
   buffer — which is invisible when the interpreter hands out fresh
   buffers and silent corruption when the compiled route hands out cached
   memory (#2128), forcing a defensive copy at the ECALL boundary (#2135).
   `list2arr_nd()` tokenizes a private copy instead; the borrowed-input
   call sites (`vadd`/`vsub`/`vmul`/`vdot` and the vector family, `vmag`,
   `vunit`, `choose`, `ledit`, `regmatch`/`regmatchi`) now use it.  The
   endgame is a `const`-qualified argument contract and the removal of the #2135
   copy; remaining direct-tokenizing builtins convert in later
   passes.

 - **Semicolons inside expressions are no longer dropped.**  The HIR
   lowering had no case for `AST_SEMICOLON`, so it fell to a default arm
   that lowers unhandled nodes to an empty string.  Every `;` inside a
   function argument silently disappeared on the compiled route — the
   default configuration — while the interpreter and 2.13 kept it:
   `[strcat(hello; world)]` returned `hello world`, and `[ansi(r,a;b)]`
   returned `ab`.  No function call was needed to trigger it; ordinary
   prose lost a character with a plausible-looking result.  An audit
   confirmed this was the only missing node type of the nine declared.
   (#1237)
 - 2.13's one-call-per-region rule is restored.  `EV_FCHECK` marks the
   first `(` in a region as a candidate function call, and 2.13 clears it
   once that opportunity is used, so a later call in the same region emits
   as literal text.  This is what keeps ordinary speech from evaluating —
   a player typing `I tried add(1)` must not have it evaluated, while
   `[add(1)]` must be.  2.14 applied the rule in one of the two places
   that evaluate such a run, so it was dead exactly where it mattered.
   Fixed for function arguments (#1214) and at eval-bracket top level
   (#1238).  Note this is user-visible: `[strcat(x add(1,2) y)]` now
   returns `x add(1,2) y` rather than `x 3 y`, and
   `[add(1,2) mul(3,4)]` returns `3 mul(3,4)` rather than `3 12`.
 - The rule is now uniform across region kinds (#1246).  It briefly
   applied only outside eval brackets, because 2.13 treats a bracket's
   candidate function name as the accumulated *output* and folds
   preceding text into it — `[x add(1,2) y]` yields
   `#-1 FUNCTION (X ADD) NOT FOUND` there.  2.14's tokenizer cannot
   express that, and the two 2.14 routes disagreed on the shape.
   Settled in favour of literal text, which is the compiled route's
   answer and the better one: `[x add(1,2) y]` returns `x add(1,2) y`.
   Also resolves the same divergence for inline `subeval()` (#1162) and
   restores 2.13's verbatim echo for `[strcat(x (add(1,2) y)]`.
 - A failed function lookup now ends its eval-bracket region, matching
   2.13, which had been recorded as a known divergence in the draft of
   this release (#1247).  The failure family was mapped with a dedicated
   corpus before the change, so the blast radius was known rather than
   guessed.
 - **The parity corpus grew to 163 shapes** over the cycle, probing call
   position, arming and nesting rather than trying to describe a grammar.
   The two 2.14 routes are driven over it identically, and the remaining
   known disagreements with 2.13 are deliberate: pinned `name (args)`
   shapes, and cases where 2.13 reports an error and 2.14 prints plausible
   text, which is an open design question rather than a defect.  The 2.13
   leg is added when a built reference tree is pointed at by
   `MUX213_ROOT`, so a full three-engine adjudication is opt-in.
 - Nested parentheses are balanced when scanning function arguments
   (#1219).  Measurement later showed the depth counter and 2.13's closer
   stack agree on the crossed-nesting corpus, so the remaining `XN_*`
   divergences have a different cause (#1248).
 - `ifelse()`/`if()` conditions are decided with `xlate()` rather than
   `atol()`, matching the interpreter (#1157).

## Internationalization

New this release, and the single largest thread in it.  Server messages can
now be translated, with the machinery, the catalogues and the guards that
keep them honest all landing together.  NLS is opt-in at build time via
`--enable-nls`; a tree built without it behaves exactly as before.

 - Optional gettext plumbing for server messages (#1419).  Prose is marked
   with `M_()`, which is opt-in per string, while `T()` keeps its existing
   meaning as a UTF-8 cast — so marking is deliberate and reviewable rather
   than a blanket sweep (#1444).  Literal `#-1` softcode tokens route
   through `S_()` instead, because they are protocol, not prose (#1475).
 - **A `language` directive in `netmux.conf`**, and one catalogue reader
   used everywhere (#1702).  Catalogue names reject path separators.  An
   unrecognised catalogue policy used to take the lenient path silently;
   it now says so (#1419).
 - **Spanish and Korean catalogues** (#1419).  Korean was chosen as the
   second locale deliberately, for what a non-Latin, non-European language
   can disprove that a second Romance language cannot — and it earned its
   place immediately by exposing both of the following.
 - **`%N$` positional arguments implemented in `mux_vsnprintf`** (#1623).
   Translations frequently need to reorder a sentence's arguments, and
   `msgfmt` accepts `%N$` happily — but the runtime did not, so a valid
   catalogue could compile and then misformat at the point of use.
   Catalogues now reject non-fuzzy `%N$` until the runtime supports it,
   and then the runtime learned to.
 - **Plural forms via `ngettext`** (#1622, #1661), replacing hand-rolled
   English suffix logic that no other language can follow.  Count-bearing
   messages were split so each count can be pluralised independently —
   the `@mail` folder summary is the clearest case (#1717) — and plural
   morphology baked into a msgid is now a defect rather than a style
   choice.
 - Whole sentences are the translation unit.  Mixed `T()`/`M_()` fragments,
   pre-spaced multi-column headers, and one-word msgids assembled at the
   call site were converted to whole-sentence formats across speech, look,
   page, home/dropto, channel join/leave and connect/disconnect (#1723),
   and per-label header extraction replaced the old blob msgids.
 - `@decompile`'s `@set`/`@power` command templates are deliberately *not*
   translatable (#1674) — they are commands to be pasted back, not prose.
 - Catalogues are built with `msgfmt -c`, so a bad translation cannot
   compile.  Empty msgids are never passed to gettext, which would return
   the catalog header (#1443).
 - Windows gets NLS too, via a built-in catalogue reader, since MSVC ships
   no gettext (#1419), with the macros mirrored into `autoconf-win32.h`.
   NLS probes were also moved after C++17 setup in `configure`, where they
   had been silently failing (#1477).

## Lua Scripting and the Lua JIT

Also new, and the second-largest thread.  Lua chunks now compile through
the same bytecode → HIR → DBT pipeline the softcode JIT uses.

 - **`lua_jit` defaults on** (#1325).  Set `lua_jit=0` to diagnose a
   suspected compiled-path bug.
 - The compiled path was brought up in stages behind a default-off gate
   (#1309) and only flipped after the tests could see it actually execute
   — which took three attempts to get right, described under Tests below.
 - Nesting is supported: Lua runs under the softcode JIT via per-depth run
   contexts (#1326), and the shapes that only nesting makes reachable are
   covered.
 - **The named bridge was deleted rather than repaired** (#1519).  All
   twelve `__lua_*` bridge ECALLs had never once executed, due to a name
   mismatch that no test could see.  Making them work was measurably worse
   than failing closed, so the dead path was removed and the bridge
   rebuilt around dedicated opcodes.
 - On the new opcode path: table constructors, integer-keyed and
   string-keyed stores, `#t` on a table (which fixes #1424 at the root),
   library calls with integer and string results, bare-global calls,
   `OP_TAILCALL` as call-then-return, float arguments over the `FMV.X.D`
   lane, library value members such as `math.pi` and `math.maxinteger`, and
   a `carg[]` argument list supporting three arguments, handle arguments
   and void calls.
 - Values gained types.  A handle type stops VM references passing as
   values (#1579); handles carry their referent so decision sites can read
   it; `CALL_VAL` keeps call results as typed stack values; equality
   compares Lua *types*, not representations; and an `UNKNOWN` truth class
   covers tag loss (#1768).  A Lua float that stopped being a float on the
   compiled path is fixed (#1488), as are `EQK` treating `nil` as the empty
   string, and Lua truthiness for `0`, `""`, `nil` and `false`.
 - **Loops**: numeric `for`, `while` and `repeat`, under an aborting
   back-edge budget scaled to body size (#1732), with runtime bounds.
   Back edges chain through the loop-budget countdown (#1741).
 - **The compiled route is effect-free by construction** (#1751), reached
   in five phases: a post-entry decline becomes a loud failure rather than
   a silent interpreter re-run, `GET`/`SET`/`LEN` ECALLs are totalized so
   no policy decline can occur mid-run, unencodable calls are ineligible
   rather than string-coerced, `LIMITED` commits an interpreter-identical
   limit error, and a final ratchet forbids post-entry interpreter re-runs
   outright.  A purity oracle and a softcode↔Lua seam corpus (TC071–TC090)
   back it.
 - An unimplemented bridge ECALL fails closed instead of guessing (#1512),
   and a Lua error inside an ECALL no longer aborts the process (#1423).
 - Limits are real: `lua_instruction_limit` and `lua_memory_limit` apply at
   runtime (#1613), the instruction budget is read at run time rather than
   compile time (#1745), the pattern matcher is bounded on wall time
   (#1591), and Lua honours the same wall-clock alarm as the rest of the
   server.
 - `^` lowers to a native `FCALL2` pow rather than a string ECALL (#1538),
   and is documented as *not* mirroring softcode's IEEE domain guard
   (#1556).
 - `tonumber` gained a `CALL_INT` fast path for proven integers, which then
   had to learn to reject int64-overflowing literals (#1866).
 - Correctness fixes found by the differential corpus: a condition used as
   a value swallowed a block leader (#1421), chunks whose values cross a
   control-flow join are declined (#1422), signed operand fields used the
   wrong excess-K bias (#1422), the branch value must follow the branch
   taken (#1486), `EQK` must mark skip and fall-through as block leaders
   (#1761), the `mux.*` sentinel must not escape as a value (#1795),
   `#mux.args` compiles as `SUBST_NCARGS` rather than the sentinel's
   length, and outer `mux.args` is restored after a nested `lua()` runs.
 - After a code-cache flush the Lua JIT recompiles instead of dying
   silently for the life of the process (#1417) — the flush had cleared one
   side of a two-sided cache and left a stale latch, and every fallback
   returned the right answer, so nothing but a counter could see it.
   `jitstats()` reports Lua JIT counters (#1316) for exactly that reason.

## Tabular Output

Multi-column player-facing output moved off hand-counted spaces, which
break on color, on wide characters and on any translated label.

 - **`co_copy_field`** — cluster-safe column layout with color close
   (#1649).  It is the first primitive to hold four constraints together:
   a hard byte cap, a display-column count measured per cluster, PUA color
   preserved with budget reserved for a RESET so a cut mid-run never leaves
   the client in a colored state, and cuts that never land inside a
   grapheme cluster.
 - **`mux_table`**, a layout helper in libmux for multi-column notifies
   (#1667), rolled out in phases across `@clist` and `@clist/full`,
   `comlist`, `@cwho`, mail alias lists, mail folder/review list lines, and
   the staff-list family.
 - Per-label header msgids replace the old pre-formatted blob msgids
   throughout, and a test bans pre-spaced multi-column table headers so
   they cannot come back (#1667 Phase 5).
 - Channel and mail columns were relaid on `co_copy_field` (#1653), and
   `%*` width specifiers are not used with `mux_sprintf`.

## JIT / DBT Engine

 - **The eval-bracket guard is lifted and `jit_eval_brackets` now
   defaults on** (#1003), completed in phases: q-register scope coherence
   with slot resync, tracking and read materialization; conservative
   post-`ECALL` resync; and a toggle-on soak before the flip.  The
   `jiteval` conf is retired.
 - Long q-registers: the compiled route declines at entry marshal and
   gains a long-register bitmap with a read diamond, since `SUBST` slots
   are 256 bytes and a longer register would truncate on a compiled `%q`
   read (#996).
 - `@function` globals resolve from compiled softcode (#1231).
 - `ECALL` performs `check_access` for `CA_WIZARD` builtins (#1124).
 - Maximum argument count is enforced, not only the minimum (#1226).
 - Float `mul()` applies `NearestPretty` like the interpreter (#1171).
 - FP slot allocation is bounded by the compile's pool limit (#1159).
 - A static-depth watermark honors `function_recursion_limit` (#1002).
 - `n_func_calls` persists in `code_cache` (schema v13).
 - Tier-2 wrapper audit: interpreter-mirror fixes across the rv64
   wrappers, including `fun_after`/`fun_before` (#993, #980), `wordpos`
   UTF-8 (#989) and `maxArgsParsed` catenation (#988).
 - **An unrecognized AST node type no longer compiles to an empty
   string** (#1242).  The lowering's `default:` arm turned "the compiler
   does not know this node" into silent deletion of user text — the
   failure mode behind the dropped semicolons above.  It now declines
   the compile so the interpreter handles the expression, making the
   next missing case cost performance rather than correctness.
 - A failed PHI argument reservation overflows the program instead of
   silently doing nothing, which had let sibling PHIs share argument
   slots and read each other's values (#1149).  The capacity flag is
   also now checked *after* SSA construction: it had only one reader, at
   the end of lowering, so any limit reached during SSA was recorded and
   never acted on.
 - Softcode `abs()` lowers through the float path rather than integer
   `HIR_ABS` (#1150).  `abs()` is a float function (`mux_atof`), so the
   native integer form modelled the wrong function; `iabs()` keeps its
   integer semantics and its range check.  `abs(INT64_MIN)` is now
   `#-1 OUT OF RANGE` rather than a wrapped negative (#1255, #1256), and
   `fval` compares against 2^63 rather than `INT64_MAX`.
 - Chain patch sites are decoded per backend rather than as x86-64
   `rel32` unconditionally (#1152).  On AArch64 the site is a `B imm26`
   word — displacement in words, measured from the instruction — so the
   decode produced noise, never matched the stub offset, and
   `dbt_resolve_chains` classified every site as already resolved.  The
   x86-64 decode is unchanged; the entire behavioural effect is on
   AArch64.
 - **The `-1` refused-lowering sentinel is safe at the subscript rather
   than per site** (#1501).  A refused lowering returning `-1` was being
   used directly as an array index; four more such sites were found by
   UBSan after the first three were guarded (#1440, #1457).  Making the
   subscript itself safe closes the class instead of the instances.
 - `HIR_NEG` is emitted and its `INT64_MIN` fold guarded (#1258);
   `INC`/`DEC` folds wrap defined (#1259, #1260); native `max()`/`min()`
   are restored via `fmax`/`fmin` (#1273); `add_edge` rejects invalid
   block IDs (#1863).
 - **RISC-V floating-point conformance**, a family of related defects that
   a JIT-versus-interpreter differential is structurally blind to because
   both routes were wrong identically.  `FCVT.{W,WU,L,LU}.D` NaN and range
   semantics on all three backends (#1313, #1314); the float→int rounding
   mode was ignored and always truncated, on the interpreter, x86-64 and
   AArch64 alike (#1320); canonical NaN is returned rather than propagating
   operand payloads (#1337, #1353); `FMIN.D`/`FMAX.D` sNaN and signed-zero
   semantics (#1344, #1357); `FLE.D` inverted and `FEQ.D`/`FLT.D` true for
   NaN (#1359); `FSGNJ.D`/`FSGNJN.D` destroyed `rs2`'s sign when `rd`
   aliased it.  Golden values came from qemu, not from either
   implementation here.
 - Other DBT correctness: `MULH`/`MULHSU`/`MULHU` squared `rs1` when `rs2`
   was `x0` (#1361); block cache inserts are deduped by `guest_pc` (#1153);
   guest pointers handed to intrinsic stubs are bounds-checked (#1151);
   `mem_check` does not wrap for a large guest address (#1292); guest
   instruction-fetch bounds are overflow-safe (#1864); CSR `funct3` guard
   plus `fflags`/`frm`/`fcsr` support (#1333); guest loops that never reach
   the dispatcher are bounded (#1571); the FP cache is flushed before
   superblock side exits (#1338); the superblock pressure guard counts the
   whole loop body.
 - A full code buffer is recovered from rather than killing the process
   (#1315), `CODE_BUF_SIZE` is sized from the measured blob and raised from
   1 MB to 4 MB (#1388), reclamation happens only on `XLATE_FULL` rather
   than refusing (#1331), and blocks with unhandled instructions are
   refused rather than skipped (#1323).
 - `jitstats()` counters accumulate on the shared-heap path (#1929), and
   the shared-heap `out_addr` is snapshotted before `dbt_run` (#1940).
 - The stubbed set operations are dropped from the tier-2 allowlist
   (#1927); `rv64_strcat` is bounded at LBUF (#1915); `ECALL_ORD`'s write
   is bounded (#1653).
 - An unparseable `%x<body>` is consumed silently, matching the
   interpreter (#1934).
 - **`repeat()` no longer constant-folds to an empty string when the result
   would exceed LBUF** (#1954).  The compiled route folded an oversized
   `repeat()` to nothing while the interpreter returned the truncated string
   or `#-1 STRING TOO LONG`.  The guard now declines the fold on exactly
   `co_repeat`'s own refusal condition, so folding happens if and only if
   `co_repeat` would succeed.  The defect survived because the *wrong*
   answer was 0 bytes — small enough to pass the slot-pressure check that
   would have caught the correct 32767-byte one, so it hid behind its own
   smallness.

## Networking and the GANL Engine Layer

 - The GANL survey filings (#942–#953) are resolved across every engine.
   Highlights: the `epoll` engine registers `EPOLLOUT` for immediate
   connects (#942) and no longer disarms write interest without emitting
   a `Write` event (#943); the `select` engine rejects descriptors at or
   above `FD_SETSIZE` before `FD_SET` writes out of bounds (#946) and
   makes `closeConnection` idempotent (#947); `wselect` assigns
   `ev.buffer` from the saved buffer reference on `Read`, and `kqueue`
   fully populates the accept `IoEvent` (#947).
 - Engine close-ownership and `IoEvent` population are harmonized across
   engines, and the contract is written down in
   `docs/ganl-engine-contract.md` (#947).
 - `epoll` now emits a listener `Error` event on a real `accept()`
   failure rather than treating it as routine.
 - Connection-core hygiene: TLS return handling, overflow diagnostics and
   a buffer cap (#953).  A dead telnet-negotiation-timeout sweep is
   removed (#945).
 - The DNS slave protocol frames requests on newlines (#1220), drains
   under `EPOLLET`, and the slave child cap releases correctly (#1826, #1827)
   — the last of which needed `SIGCHLD` installed *without*
   `SA_RESTART`, or the cap never released at all (#1912).
 - `initiateConnect` was missing for the `kqueue` and `select` engines,
   and `initiateUnixConnect` with it (#1840); on Win32 the same gap broke
   outbound `@email` (#1801).
 - IOCP: a pending-read use-after-free and ABA (#1832), `wselect`'s
   `postWrite` ceiling (#1834), and `AcceptEx` replenishment after a
   transient post failure (#1830).
 - Close drain aborts on write failure and readiness ingress is bounded
   (#1855, #1856); an `announce` file-descriptor leak on `getnameinfo`
   failure and on accept exit is closed (#1778).
 - Telnet: duplicate option acknowledgements are ignored, NEW-ENVIRON
   next-var handling corrected, `USER` sanitized, and the CHARSET UTF-8
   reset fixed (#1811–#1814, #1816).
 - WebSocket: empty frames are dropped and commands capped at LBUF-1
   (#1818, #1819), with a wire-level payload cap and a `save_command`
   defense; the login path charges `input_tot` (#1807); the GET preface
   split is handled (#1800).
 - `CREATE` respects the `max_players` cap (#1806); `find_oldest` sees a
   second session and `SESSION`/`SOCKET` formats are full-width (#1808, #1809);
   `proto_detect_len` is initialized and grace-timeout preface
   replay is bounded (#1800).
 - `CLOEXEC` restart policy, and `SIGFPE` routed to the fatal handler
   (#1823, #1824).

## TLS

 - OpenSSL write path hardened: renegotiation disabled and plaintext
   retained across retries (#948, #949).
 - Schannel hardening: a cleartext-downgrade gap closed, large writes
   chunked, and TLS 1.3 support (#950, #951, #952); Schannel also accepts
   PEM certificate/key pairs (#975).
 - The Schannel `AcceptSecurityContext` contract is honoured and handshake
   `EXTRA` data cleared (#1850, #1851).
 - TLS reassembly buffers are capped and the OpenSSL cipher list pinned
   (#1282); Hydra defers `WILL EOR` until the handshake completes and caps
   TLS egress (#1846, #1847).

## Front-Door Defenses

New, and off by default where behaviour could surprise an existing site.
These bound what an unauthenticated or abusive source can consume.

 - Per-source cap on pre-authenticated connections (#1013).
 - Per-source failed-login throttle, with refusal-log damping informed by
   Rhost's approach (#1014).
 - Per-source connection-rate limit covering connect/disconnect churn
   (#1017).
 - Graduated site rules with a per-entry connection threshold (#1015),
   stored per control group (#1034).
 - Anti-runaway input backlog cap, with `save_command` owning
   `input_size` (#1010).
 - Pool memory footprint budget, defense-in-depth and off by default
   (#1012).
 - The per-command wall-clock alarm is honored on the DBT path (#1011).
 - New refusal types are broadcast to SiteMon (#1018).
 - Wizard players are exempt from the CPU guard's collateral HALT (#920).

## Passwords and Digests

Password storage was salted SHA-1 at **one round** on both platforms.  Per
password random salt already defeated the naive "equal hashes mean equal
passwords" comparison, so the weakness was never SHA-1's deprecation —
it was speed.  The realistic adversary is someone holding a backup, and
against that adversary a single round is cheap to attack offline.  Rounds
are the fix, not the hash.

 - **New passwords are written as sha-crypt `$6$` with an explicit
   `rounds=`** (#1962).  `mux_sha_crypt` implements the standard
   construction — the same one glibc, musl and `openssl passwd` produce —
   over OS crypto primitives: OpenSSL EVP on Unix, Windows CNG elsewhere.
   Because the construction is in-tree rather than delegated to libc,
   **a password database written on Unix verifies on Windows and the
   reverse**, and `$5$`/`$6$` no longer depend on whether the host libc
   understands those formats.  macOS's `crypt(3)` does not.
 - The work factor is `password_hash_rounds`, a new configuration
   directive, **defaulting to 50000**.  It was first set to 220000 on
   OWASP guidance and then deliberately lowered (#1962): verification
   recomputes at the stored cost, so in a single-threaded server a
   hundred-reconnect burst serialized about 22 seconds of hashing and
   stalled the game for everyone.  50000 measures near 50 ms per hash on
   2.5 GHz server hardware — ten times the sha-crypt spec default of 5000,
   and about five seconds for that same burst rather than twenty-two.  The
   rounds value rides inside each hash and re-hash-on-login propagates the
   change, so existing `rounds=220000` hashes settle down to policy as
   players log in; this is a policy knob, not a format change.
 - **Re-hash on login became parameter-aware.**  A `$5$`/`$6$` hash whose
   stored rounds differ from current policy is re-encoded on the next
   successful login, so changing the directive migrates the database as
   players return rather than requiring a sweep.  Legacy conversion is
   preserved, and formats are ranked so an upgrade can never run
   backwards — with `password_methods` unset, the old code re-hashed on
   every login and would **silently downgrade a `$6$` hash to `$SHA1$`**
   after a configuration reset.
 - Every legacy format still verifies: `$SHA1$`, `$P6H$`, DES, extended
   DES, and `$1$`.  Nobody is locked out by the change.
 - **The homegrown SHA-1 is deleted** (#1963).  The non-OpenSSL backend is
   now CNG with cached algorithm handles, so the tree ships no
   cryptographic source at all — the posture already taken for TLS by
   using Schannel rather than bundling an implementation.  A generalized
   `mux_digest` entry point serves sha1/sha256/sha384/sha512/md5, which is
   why `digest(sha256,...)` and friends **now work on Windows**, where
   only literal `sha1` was supported before; two smoke cases flip from
   Skipped to Succeeded there.  Byte-for-byte output equality across the
   swap was the gating requirement, since `$SHA1$` verification, the JIT
   cache key, and the RFC 6455 `Sec-WebSocket-Accept` handshake all depend
   on those exact bytes.
 - **`digest()` and `hmac()` resolved algorithm aliases order-dependently
   on some OpenSSL 3.0 builds** (#1961).  Both used the legacy
   `EVP_get_digestbyname()`, whose name table is populated lazily when the
   default provider is first pulled in by a successful operation.  Until
   that happened, hyphenated aliases did not resolve, so
   `digest(sha-1,abc)` returned `#-1 UNSUPPORTED DIGEST TYPE` cold and the
   correct hash after any other digest had run — a different answer for
   the same input depending only on what preceded it.  Observed on
   3.0.13-era distributions (Debian 12, Ubuntu 22.04, RHEL 9), where it
   also made `make test` red; not reproducible on 3.0.20 or 3.6.2, so the
   affected range sits inside 3.0.x rather than covering it.  Resolution
   now goes through the provider-native `EVP_MD_fetch()` on 3.0 and later,
   which is deterministic from a cold process regardless of which build is
   underneath.  An `EVP_MD_CTX` leak on the unsupported-name path is fixed
   with it.
 - Both new surfaces ship known-answer suites — `make test-digest` and
   `make test-shacrypt`, also in `test-asan` — whose golden values come
   from `openssl(1)` as an external oracle rather than from the code under
   test.  That distinction has caught real bugs in this tree before: a
   round-trip test passes when encoder and decoder are wrong in the same
   way.

## Integer Width and Overflow Safety

A sweep prompted by LLP64, where `long` is 32 bits and every `mux_atoi64`
result narrowed silently on the way to its destination.  The Windows
symptom was the visible one, but most of these are wrong everywhere.

 - Softcode truthiness, `cf_size`, and the remaining `mux_atol` callers
   migrate to `mux_atoi64` (#1373); results stop being narrowed into `long`
   (#1402, #1404), with the reason the truncation stayed invisible recorded
   in `docs/` (#1406).
 - Quota, charges, queue counts, `ConnectionInfo` fields and the `conn*`
   softcode family, comsys `MAX_LOG` and timeouts, `mail_selector`, sort
   keys and the remaining product `atoi` calls all keep full width (#1402).
 - `@poor`'s limit is clamped and `hasquota`'s stored quota widened
   (#1402); `A_RQUOTA` is clamped rather than narrowed through `mux_ltoa`
   (#1408); `parse_justify_width` narrowed before its own range check;
   bench iteration counts are clamped in 64-bit before narrowing.
 - Softcode-reachable signed overflow removed from `shl`/`inc`/`dec`
   (#1472) and defined wrap given to `iadd`/`isub`/`imul`/`limath` (#1861).
 - `mux_atoi64` accumulates and negates without undefined behaviour
   (#1459); two shift-UB sites removed (#1456); `svdhash` reads its 32-bit
   words with `memcpy` rather than an unaligned cast (#1454).
 - CIDR prefixes are rejected before int truncation and before 64-bit wrap
   (#1774); the `.sqlite` path derivation is bounded (#1411).

## Comsys, @mail, and Module Storage

 - Comsys and mail modules are initialized after SQLite is open (#1190)
   and activated with their softcode state synced to the module store
   (#1191).
 - `@cdestroy`'s inverted channel lookup is corrected (#1189); `chanfind`
   matches by name; aliases are purged on channel destroy.
 - Module `PlayerNuke` teardown completed (#1193); module gag/charge/BLOCK
   and join/who/dbck brought to parity.
 - Mail: module bounds, dual-store fall-through, CC/quota/expire handling
   (#1227); write-through module bodies and `mail_db_top` (#1192); raw
   attributes used for composition so `@mail/proof` works; `MailList`
   iterators cleared before map erase.
 - **The module never wrote channel history, so `crecall` was always
   empty** (#1564).
 - **A whole-output conformance diff between the module and built-in
   implementations** (#1614) found six divergences, then drove them to
   zero: the module's command surface (#1640), all five `MOGRIFY` hooks
   and `CHATFORMAT` (#1572), ``MOGRIFY`NOBUFFER`` with engine
   `EvalWithArgs` identity, `LOG_TIMESTAMPS` in the history writer (#1570)
   read by value so the module can turn it off (#1585), and `@cwho`
   `UnparseObject` parity.
 - `@mail/fstats` counted a NUL that was never there, and the module
   carried a phantom `+1` (#1639, #1652); the module's three stats levels
   are correct (#1631); a mail body was freed on send and every message
   carried a trailing byte (#1587).
 - The nine discarded `SetAttribute` results in comsys and mail are checked
   (#1620), as are the storage writes both modules were discarding (#1630);
   the module may write engine-owned channel attributes (#1585).
 - `@cset/log` reports why it failed instead of blaming the value (#1555);
   `@cboot`'s victim notify names the executor.
 - `CResultsSet` fields, channel names and `malias` caps are bounded
   (#1874, #1875, #1878).
 - Raw `snprintf` is banned in player-facing paths across comsys, mail and
   the JIT, converted to `mux_sprintf` with a build-time ratchet (#1653).

## Database, Objects, and Players

 - SQLite is never nuclear-cleared after a create-object reconcile failure
   (#1179).
 - `CURRENT_SCHEMA_VERSION` bumped to 13 so the v12/v13 migrations run.
 - Create freelist, `purge_going` and reverse `@open` hardened.
 - `@clone/preserve` re-links without stealing ownership (#1181).
 - The pcache entry is dropped on player destroy, avoiding a recycle leak
   (#1180).
 - Scheduler enqueue success and flatfile write failures are checked
   (#1871, #1869).
 - `@cron` rejects trailing tokens after a five-field schedule (#1870).
 - `@include` runs as the includer, not the source object (#1279); NOEVAL
   boolean hooks read their content (#1280).
 - The `@list` cache aborted the server on `%f` (#1382, #1400).
 - `GAME_CONFIG` — game-policy configuration now reaches modules (#1654).
 - A configuration file that cannot be opened or read is fatal rather than
   ignored (#1601).

## Reliability and Restart

 - Core dumps and panic-restart are restored on fatal signals (#1127, #1129).
   
 - The `#1141` restart fail-open is closed.
 - The alarm worker thread starts lazily rather than in a static
   constructor, and is constructed before being marked started.
 - `%z` is supported in `mux_vsnprintf`, unbreaking netmux startup.
 - Softcode `TRACE` output is restored (#1023).
 - Driver basket values are re-pulled from `cf_seconds` and `cf_dbref`
   (#1222).
 - `DS_NEED_PROTO` timeout fallback for server-first clients (#1074).
 - The driver fails closed when required COM interfaces are missing
   (#1798), rather than reaching the main loop without them.
 - `muxscript` unwinds the module library when startup fails (#1598),
   turns logging on so server diagnostics stop being discarded (#1633),
   and breaks a stubslave shutdown recursion that had been misread as a
   teardown use-after-free (#1939).
 - `libmux`'s `CanUnloadNow` returns `MUX_S_FALSE`, not `MUX_S_OK` (#1535);
   the module transport fails cleanly when used before init (#1362);
   `@list modules` says so when it cannot reach the slave (#1535).
 - Hydra's `WorkQueue` gained a cancellation path so shutdown cannot hang,
   and completes cancelled work items rather than queueing them (#1286).
 - `safe_copy_buf` never hands `memcpy` a null source (#1458), and
   `safe_chr` evaluates its argument exactly once (#1930 class) — the
   latter found by writing the test against the real `alloc.h` instead of
   a replicated copy (#1948).

## Softcode Functions

 - `art()` can return "an" again (#1170).
 - `hastype()` matches full type names, and its error no longer grows a
   stray `0`.
 - `wordpos()` indexes by grapheme cluster rather than byte offset.
 - `json(array/object)` emit whole-tail elements and use `split_token`.
 - `printf()` width/precision accumulators are clamped against signed
   overflow.
 - New: `lcat()`, a list-consuming string joiner with grapheme
   round-trip.
 - Help entries added for 15 public builtins that had none (#1167).
 - `%i`, `%o` and floating point implemented in `mux_vsnprintf` (#1416);
   an unimplemented conversion is echoed rather than aborting (#1429), and
   formatting stops there rather than continuing (#1445).

## Unicode

 - **Composition no longer crosses an intervening combining mark** (#1905),
   a correctness bug in NFC normalization.
 - Three UAX #29 conformance gaps closed in `utf8_next_grapheme`,
   including GB11 and GB12.
 - Performance: the 512 KB NFD buffer is kept off the `utf8_normalize_nfc`
   fast path, `utf8_is_nfc` skips the DFA traversal for ASCII (#1907), and
   GCB/ExtPict lookups gain an ASCII fast path (#1910).  The 1.5 MB set-op
   scratch buffer moves off the stack (#1903).
 - `%x<>` emits v5 SMP truecolor (#1933); `no_flash` is honoured on the
   live `co_render_*` paths (#1935); `WP_SAFE` no longer spins when the
   output buffer fills (#1930).

## Clients, Proxy, and Mobile

 - Line and telnet SB reassembly buffers are capped in the console client
   and extended to web, tf, Android and the Win32 GUI (#1788, #1787).
 - Proxy: the charset UTF-8 encode walk is bounded past input end (#1885);
   WebSocket fragmentation/UTF-8 and grpc-web parsing fail closed
   (#1886, #1887); unknown listen types are rejected instead of silently
   defaulting to Telnet (#1895); out-of-range listen and game ports are
   rejected (#1897).
 - Web and mobile MCP multiline reassembly is capped (#1889, #1893).
 - **Hydra passwords are kept out of `worlds.txt`** (#1891), and Android
   never persists Hydra secrets without `EncryptedSharedPreferences`
   (#1892).
 - Hydra gRPC residuals: caps, encoding and PID (#1265–#1269).

## Converters

 - P6H/T6H to t5x forces the mandatory LINK/ZONE fields.
 - Attribute-name encoding is sized from `strlen` (#1087).
 - `SetNumFlagsAndName` encodes attributes from the heap, and
   `ConvertT5XAttrName` uses a heap string (#1879) — found with ASan on a
   long attribute name.

## Windows and MSVC

 - The `tests/` harnesses build with MSVC (#1441), which found real
   defects; the DBT/RV64 tests now run on Windows, **executing the
   `x64_win64` backend for the first time**.
 - `/utf-8` added to the MSVC projects, the 11 UTF-8 BOMs removed, and
   editors stopped from re-adding them (#1499).
 - `db_load.bat`/`db_unload.bat` made to work at all (#1336); the Unix
   `db_load`/`db_unload`/`db_check` scripts run from the game directory.
 - No module could load under `muxscript`, for two reasons (#1594).
 - Windows smoke builds its tools without `make` (#1347, #1414), and a
   stale `bin/` cannot survive into the next run.
 - `PerfSmokeWin`, an ETW CPU-sampling analog of `PerfSmoke` (#1920).
 - Hashing moves onto CNG, which retires the last bundled crypto source
   and gives Windows the full `digest()` algorithm set and the same
   password format as Unix (#1962, #1963) — see Passwords and Digests.

## Build System

 - **PCRE2 and OpenSSL are found via `pkg-config`**, and OpenSSL is probed
   before use — no `CPPFLAGS`/`LDFLAGS` are needed on any supported
   platform now, with `--enable-nls` on macOS the sole exception.
 - `--enable-sanitizers` added, and `configure` regenerated with autoconf
   2.73.  `make test-asan` reaches the suites it was missing (#1467), and
   `tests/netaddr` honours the tree's sanitizer flags (#1522).
 - `--enable-nls` added (#1419); NLS probes deferred until after C++17
   setup (#1477).
 - `--enable-stubslave` compiles under clang (#1293).
 - `make clean` no longer deletes the tracked Ragel output `color_ops.c`
   (#1958).  It was in `CLEANFILES`, so every clean rebuild regenerated it
   and left the tree dirty with `#line` churn that varies by Ragel build
   (#1950).

## Audit Sweep

The systematic pass-by-pass audit continued through the cycle, reaching
**Pass 15**.  Passes 1 through 9 landed the #1039–#1200 band; Passes 10
through 15 added the Hydra gRPC residual (#1265–#1269), TLS buffer caps
(#1282), the `@include` executor (#1279), attribute-cache coalescing
(#1284), the Lua bridge permission gates (#1287), and the networking batch
in the #1800s that dominates the GANL and TLS sections above.  Two residual
re-scouts and a closeout are recorded in `docs/` alongside the coverage map
in `docs/audit-coverage.md`, which tracks where each slice was last looked
at and what remains.

## Tests, Tooling, and Documentation

 - **A 2.13/2.14 parser parity jig** (`tests/parity213`, opt-in via `make
   test-parity213`).  Function-call recognition is context sensitive in
   ways a tokenizer cannot decide, and the grammar is not well-formed, so
   the specification is what 2.13 actually does.  The harness drives up to
   three engines — 2.14 compiled, 2.14 interpreted, and a real 2.13
   reference — identically over a socket, and carries a verdict column
   recording which engine is right per shape.  It found #1214, #1237 and #1238.
   
 - The parity probe reader was itself desynchronizing under load and
   attributing output to the wrong shape; it now frames a line at a time
   and ships a deterministic reader selftest that runs before any
   measurement is trusted (#1233).  A dropped probe row can no longer
   become a verdict (#1368).
 - A GANL engine regression harness (`mux/ganl/tests`, `make test-ganl`),
   including wselect and iocp coverage on Windows, plus a `ConnectionBase`
   harness and a Windows MSBuild runner (#1857, #1858).
 - A live network+queue stress harness, and live scenario coverage for
   wildcard capture and for telnet negotiation/CHARSET/SB overflow.
 - `netaddr` subnet unit tests wired into `make test`.
 - Known-answer suites for the digest backend and for sha-crypt
   (`make test-digest`, `make test-shacrypt`), pinning the surfaces whose
   bytes may never change — `Sec-WebSocket-Accept`, the `$SHA1$` and
   `$P6H$` password shapes, and the sha-crypt spec vectors.
 - Large smoke-suite expansion: error-path coverage across dozens of
   functions, the eval-composition family, the regexp family, type and
   flag predicates, pronouns/art/time formats, and jit_diff corpus shapes
   for float, branch and nested evaluation.
 - `testcases/smoke.flat` is no longer tracked (#1205); it is generated.
 - **The DBT test islands were consolidated into `tests/dbt`** and the
   RV64 execution harness wired into `make test` — `mux/modules/engine/`
   `dbt_test.cpp` had never been part of any build.  The suite now builds
   five binaries: chain, cache, interp, exec and a new instruction-level
   **differential fuzzer** that runs random RV64 sequences through both the
   interpreter and the DBT, comparing all 64 registers and delta-debug
   shrinking any mismatch.
 - The chain harness builds *all three* backends — a64_sysv, x64_sysv,
   x64_win64 — into one binary on every host, because #1152 survived
   precisely by living in a backend nobody exercised, and it has no skip
   path that could quietly degrade into testing nothing.  Round trips alone
   are not enough: they still pass when encoder and decoder are wrong in
   the same way, so the anchors are golden byte patterns taken from a
   disassembler rather than from the code under test.
 - **A differential test cannot see a bug both routes share.**  The FCVT
   family (#1319, #1320) was exactly that — interpreter and DBT truncated
   identically, so the fuzzer called it clean.  The conformance tables now
   carry golden values taken from qemu.
 - **Coverage sweeps closed the unreferenced-builtin gap** (#1160): 11
   builtins with no coverage at all, then object-topology, list-by-type,
   dice, grep, server-info, zone lists, power and visibility matchers,
   server and descriptor meta, softcode mutators, command helpers, emit,
   pose, `conn*`, reality offline paths, the ten channel query functions,
   `ctime()`, and finally `verb()` — the last uncovered mutator (#1380).
   A coverage audit tool ships with them, and it had to be taught not to
   count builtins this build does not have.
 - **Several assertions could not fail, and were fixed rather than
   trusted** (#1413, #1433, #1434 families): TC005 needed the shape that
   fails everywhere, cron asserted its actual state instead of logging
   `Succeeded`, the upload no-match check became fatal once its baseline
   was zero (#1391), and a general guard now rejects smoke cases that
   cannot fail.  Error-path assertions no longer embed parenthesised error
   text (#1249): `#-1 FUNCTION (RIGHT) EXPECTS 2 ARGUMENTS` written inside
   another function argument truncated at the first `)`, and the leaked
   tail closed the enclosing `cand()` early — so arity cases passed
   *vacuously*, on exactly the tests written to catch those bugs.
 - **Asserting the Lua JIT actually executes** took three passes (#1324, #1426):
   first that it was asked, then that it ran, then that it ran the
   case in question and reported what declined.  A probe written in tail
   position compiles to `OP_TAILCALL` and declines before lowering, so a
   survey of such probes reads as uniformly healthy.  An AGREE decline
   ratchet keeps 32/34 from regressing.
 - `make test` runs smoke on **both** evaluation routes (#1243), since a
   defect present only on the interpreted route otherwise passes silently.
 - **`make test` reports a build-configuration banner** (#1946) and repeats
   it in the summary, because most optional features default to NO and
   their tests skip cleanly when absent — so a green run means different
   things on different boxes.  `EXPECT_CONFIG="jit=yes"` lets a box assert
   the job it exists to do.  The banner aborts if the tree was reconfigured
   without a rebuild.
 - The summary runner runs every target and reports, instead of aborting at
   the first failure (#1912), and reports the skip count separately instead
   of absorbing it into PASSED.  Absent features skip rather than fail, so
   Windows is green (#1641), without holding a red build over a platform
   that cannot comply (#1594).
 - Four orphan suites were wired into `make test` (#1917, #1953) — harnesses
   that built and passed but that nothing ran.  The last of them, the SQLite
   storage backend, hid longer than the others because `test-dbt` contains
   `test-db` as a substring, so a grep for the shorter name matches the
   longer target and stops looking.
 - A blob staleness guard fails when `softlib.rv64` is stale or unbuildable
   (#1924), comparing hashes only where the toolchain matches.
 - The nine standalone harnesses track their header dependencies (#1952),
   after a negative control came back green only because the binary was
   never rebuilt — the suite could not have failed, and said so in the shape
   of a pass.
 - NLS test infrastructure: a static guard on marking and catalogues
   (#1505), a runtime oracle for the `xx` pseudo-locale (#1523) and for
   Korean, a build-time format-string guard that accepts `S_()` and `N_()`
   but never `M_()` (#1480), and a check that finds a real non-C locale
   before asserting translation.
 - Comsys/mail conformance, cross-implementation handoff (#1589) and
   command-parity harnesses; `make test` fails when a configured module did
   not load (#1572) and pins which implementation answered (#1581).
 - Live scenario coverage for the wall-clock budget (#1597) and for the Lua
   half of it (#1591).  One scenario driver was retracted outright because
   its premise was wrong (#1602) — `muxscript` never arms the alarm clock,
   so no wall-clock path is testable under smoke.
 - `tests/slave` asserts the peak child count from the slave's own report
   rather than a sampled `/proc` scan (#1912): a poll cannot see a maximum
   it did not sample, so the assertion was measuring the sampler.  A
   hermetic child-cap burst with stalled children backs it (#1853).
 - Smoke no longer deletes the previous failure's artifacts on the next run
   (#1544), signals its completion semaphore exactly once per file (#1495),
   and no longer leaves the runner standing in a test room (#1386).
 - `tools/ansify` — a new Ragel-generated converter from MUX percent-color
   to ANSI.
 - Documentation: a server-i18n feasibility study and surface measurement,
   the Lua JIT product plan and its journey article, tabular-notify design
   notes, the post-entry contract for #1751, DBT portability notes, and the
   LLP64 commentary explaining why the width truncation stayed invisible.

## Known Follow-ups

 - Function-argument parenthesis matching is a depth counter rather than
   2.13's closer stack, which differ on unbalanced input (#1248).
   Measurement showed the counter matches 2.13 on the crossed-nesting
   corpus, so the remaining `XN_*` divergences have another cause.
 - `abs(-9223372036854775808)` is now `#-1 OUT OF RANGE` on both routes
   (#1255, #1256), matching `iabs()`.
 - The `#1667` tabular migration covers the channel, mail and staff-list
   families; other multi-column notifies remain on hand-counted spaces and
   are tracked in the design note.
 - Spanish and Korean catalogues cover the player loop, comsys and mail
   tranches; the remaining server surface is marked but untranslated.
 - Ragel outputs still regenerate with different `#line` directives
   depending on the Ragel build, so regenerating one dirties the tree with
   churn that is not content (#1950).  #1958 removed the most frequent
   trigger by keeping `make clean` from deleting `color_ops.c`, but the
   underlying nondeterminism remains.

# Changes in 2.14.0.9 (2026-JUL-14):

This release is a stability and hardening follow-up to 2.14.0.8: a
file-descriptor leak in the GANL networking stack and a connect-time crash
loop are fixed, the database load paths get a second memory-safety pass
under the corrupt-database threat model, the @mail and mail-alias
subsystems are migrated to RAII/STL storage, and the Omega flatfile
converter gains full cross-server (PennMUSH, RhostMUSH, TinyMUSH) color
interoperability.  It also carries a round of JIT/interpreter parity and
performance work and a large expansion of the smoke-test suite.

## Networking

 - A descriptor leak in the `epoll` engine is fixed.  The abnormal-
   disconnect path (`EPOLLERR`/`EPOLLHUP` — a client `RST` or hangup)
   emitted a close event but, unlike the graceful and outbound-failure
   paths, never closed the socket or removed it from the engine, so every
   abrupt disconnect leaked one descriptor, left registered in `epoll`
   forever.  A busy game accumulated tens of thousands of orphaned sockets
   over its uptime.  `handleClose()` now closes the descriptor on the
   abnormal path as well; verified live (40 `RST` disconnects leaked 40
   descriptors before the fix, 0 after).
 - When `ConnectionBase::initialize()` fails to associate its context, the
   accepted socket is now closed rather than leaked, matching the sibling
   failure branches.
 - A rate-limited `NET/STAT` socket-accounting log line (logical DESCs vs.
   the adapter's connection maps vs. the OS descriptor count, plus
   accept/close churn) was added to localize where sockets accumulate.
 - GANL console shutdown now handles a Windows logoff cleanly.

## Reliability and Restart

 - A `fork()`-with-locked-mutex deadlock that could hang the server after
   days of uptime is fixed.  The alarm clock (the runaway-softcode/PCRE CPU
   limiter) is a `std::thread` plus condition variable whose mutex is taken
   briefly on every command.  The stubslave, database-dump, and helper-
   process children each called `alarm_clock.clear()` immediately after
   `fork()`; since `fork()` copies only the calling thread, a child that
   forked during the alarm thread's mutex window inherited that mutex locked
   with no owner and self-deadlocked in `clear()` before `exec`.  A later
   stubslave reboot then blocked the parent forever in `waitpid()`, parking
   the whole network loop — idle, no CPU, refusing new connections — until a
   manual restart.  The children now reset the lock-free `alarmed` flag
   instead of taking the mutex, and the parent's blocking `waitpid()` calls
   are bounded (poll, then `SIGKILL`) so a wedged child can never stall the
   server.
 - A connect-time crash loop is fixed.  A player whose `A_LOGINDATA` was
   truncated or malformed made `decrypt_logindata()` dereference a null
   field pointer and `SIGSEGV` on connect; and, separately,
   `unset_signals()` spun forever on a missing loop increment instead of
   restoring the default handlers, so a caught crash pinned the process at
   100% CPU in the signal handler and defeated crash-driven `@restart`
   recovery.  Field reads now return an empty string rather than null, and
   the signal-reset loop is fixed, so a bad `A_LOGINDATA` fails safe and a
   crash restarts as intended.  `record_login` also warns on a malformed
   `A_LOGINDATA` read.
 - Connection, idle, and server-start times now survive `@restart` past
   2038.  They are 64-bit Unix-second counts but were round-tripped through
   the 32-bit `dbref` channel in `restart.db`, truncating after
   2038-01-19 and corrupting the WHO "On For" column for any session
   spanning a restart.  They are now serialized as 64-bit and `restart.db`
   is bumped to version 5 (older versions still read).  A missing
   `EPOCH_OFFSET` in the `time()` fallback of `GetUTCLinearTime` was also
   fixed.

## Database Load Hardening

A second memory-safety pass over the database load paths (flatfile reader,
@mail/mail-alias loader, SQLite bulk attribute load) under the
corrupt-or-crafted-database threat model, covering code the June pass
(#806/#808/#841/#843) did not reach:

 - `getstring_noalloc` no longer overflows its static buffer.  Both the
   escaped-string refill path (a mis-accumulated byte count) and the legacy
   continued-line path (no capacity guard) could march past the buffer on a
   crafted >64 KB quoted string; both now track the space remaining.
 - The mail-alias loader (`malias_read`) now clamps the recipient count it
   reads from the file, and `make_numlist` bounds both its alias-expansion
   and direct-recipient copies, so a crafted `mail.db` alias can no longer
   overflow the fixed recipient stack array.  The mail-alias table also
   resets its count and capacity when an allocation fails, so an oversized
   count can no longer leave it pointing at freed or undersized storage.
 - The SQLite bulk-load paths now clamp attribute value lengths to
   `LBUF_SIZE`, matching the write and single-read paths, closing a heap
   overflow on the first read of an over-long value written directly into
   the database file.
 - `get_list` now stops at end-of-file instead of spinning forever (and
   flooding the log) on a flatfile truncated mid-attribute-list, and the v2
   lock parser (`getboolexp1`) frees its partial subtree on each
   malformed-input error path.

## @mail and Mail-Alias Storage

The @mail and mail-alias subsystems were migrated from manual C-style
arrays and hand-managed string lifetimes to RAII/STL storage, eliminating
the class of leaks, allocation-failure state corruption, and out-of-bounds
accesses that motivated the hardening above:

 - The mail-alias table is now a `std::vector<std::unique_ptr<malias_t>>`
   with `std::string` names; the manual `new[]`/`delete[]`, optimistic
   size updates, and defensive null guards are gone.
 - Mail bodies use a `std::vector` of `std::string`, and mail headers own
   `std::string` fields with per-player `std::list` storage, removing the
   manual `MAILBODY` array and all `StringClone`/`MEMFREE` lifetime
   management.
 - Two regressions introduced by the migration were caught and fixed: the
   SQLite write-through insert for newly sent mail was restored (it had
   become dead code, risking a lost message on a crash before the next full
   sync), and a mailbox-full off-by-one that cut the effective per-player
   limit by one and inflated the "mailbox is full" count was corrected.

## Omega Flatfile Converter

The Omega cross-server flatfile converter gained full color
interoperability across PennMUSH, RhostMUSH, and TinyMUSH, plus
current-format support and a memory-safety pass:

 - Current (v5, 2.14) flatfiles are now supported, and the per-channel
   delta PUA color codec was restored so 2.13 (v3/v4) flatfiles round-trip
   byte-exact.
 - Color is now carried across every conversion direction: import from and
   export to PennMUSH inline markup and RhostMUSH `%c` codes, and 256- and
   24-bit color is preserved across TinyMUSH (raw-ANSI) conversion and
   across the v4→v3 TinyMUX downgrade (previously reduced to 16 colors).
   Latin-1 text is also preserved on the TinyMUX→TinyMUSH path (accented
   characters had been turned into `?`).
 - The `@decomp` extraction helpers no longer silently truncate large
   attributes (buffers doubled to `2*LBUF` with a clean-boundary warning on
   overflow), and a latent PennMUSH markup buffer overflow on color-heavy
   values was fixed.
 - AddressSanitizer over the full conversion matrix found and fixed five
   latent memory-safety bugs (allocator mismatches and a stack
   use-after-scope on the cross-family paths); an ASan harness, a
   color-stress fixture, and a converter test pool were added.
 - The `-v` version selector was replaced with a self-describing per-family
   registry (canonical ids, aliases, `latest`/`oldest`/`same`, and an
   `omega --list`), and the detected input and produced output versions are
   now reported.

## JIT / DBT Engine

 - The JIT now declines cleanly when its Tier-2 blob (`softlib.rv64`) is
   missing.  The blob-presence check sat inside a once-only init block, so
   only the first call declined and every later call ran the JIT without
   the blob, producing silently wrong results for some compiled shapes.
   The check is hoisted so a blob-less build falls back to the interpreter
   on every call, and the missing blob is logged once. (#875)
 - `member()` now compares color-stripped words, matching the compiled
   `co_member` and the rest of the word-comparison family; a colored list
   or target previously never matched in the interpreter.  (Found by the
   JIT differential fuzzer.)
 - The Tier-2 `left`/`right` wrappers are now grapheme-cluster-aware and
   range-check negative counts, matching the host functions, and `left()`
   is now a first-class function (with `strtrunc()` as its documented
   synonym) rather than a config-file alias, so it is visible to the
   function table, the JIT allowlist, and tooling.
 - `#$` no longer leaks into `switch()`/`switchall()` pattern evaluation on
   the AST fast path, which had diverged from the interpreted path. (#857)
 - A `cand()`/`cor()` chain that bails to the interpreter mid-chain (a
   runtime-integer argument followed by a runtime-string one) no longer
   crashes or emits garbage; the partial fast-path lowering is now rolled
   back cleanly before the fallback. (#858)
 - `ljust()`/`rjust()`/`center()` now range-check the requested width
   before narrowing it, so a large width (e.g. `ljust(x,999999)`) reports
   an out-of-range error instead of silently wrapping to a bogus column
   count; the interpreter and Tier-2 paths now agree.
 - `fmod()` on non-IEEE-SNaN portability builds now guards the divisor
   rather than the dividend, so `fmod(0,3)` is `0` and `fmod(x,0)` is
   indeterminate (they were inverted).  Dead code on the primary build.
 - A muxscript death mid-run is now reported as a crash by the smoke
   harness instead of being silently swallowed, and the HIR compiler
   poisons and abandons a compile that overflows its instruction/block
   capacity, falling back to the AST evaluator. (#859)

## Performance

 - `NearestPretty` gained an integer fast-path that skips the 9× shortest-
   decimal search for whole-number results — the common case for integer
   list math — measured at roughly −35% on `iter(lnum(100),mul(%i0,%i0))`.
 - `run_cached_program` now populates only the substitution and argument
   slots a compiled program actually reads instead of all ~45 every call,
   dropping the per-call floor of a cached eval from ~0.40 to ~0.15 µs.
 - `co_find_delim` — the shared delimiter scanner under `first`/`rest`/
   `extract`/`words`/`iter` — gained a `memchr` fast path for ASCII
   delimiters (safe because internal color and multi-byte UTF-8 bytes are
   all ≥ 0x80), measured at roughly −24% on list-walk benchmarks.

## Console and Memory Safety

 - The console input line and cursor are now clipped to the window width in
   `redraw_input()`, so long input no longer wraps onto the status bar and
   the cursor stays on-screen on narrow terminals.
 - The `atr_get`/`alloc_lbuf` RAII migration continued: `create_player`'s
   trimmed-password buffer is now an owning `LBuf`, so its several
   early-return paths free automatically.

## Build, Tests, and Documentation

 - A top-level `LICENSE` file (Artistic-1.0 plus the revised TinyMUD
   notice) and a `CONTRIBUTING.md` were added, and `AGENTS.md` was
   corrected to the 2.14 build workflow.
 - The smoke-test suite was substantially expanded with error-path and
   boundary coverage across many softcode functions (argument-count and
   width boundaries, divide-by-zero, no-match `switch`/`case`, Unicode and
   RTL handling, permission and malformed-syntax paths, and more).

# Changes in 2.14.0.8 (2026-JUN-15):

This release pairs a broad security and correctness pass with several
larger features: a unified date/time parser, a tiered storage cache with
speculative prefetch, a substantial hardening and expansion of the GANL
networking stack, and continued JIT/interpreter parity work.

The security and correctness pass covers the softcode evaluator, the
JIT/DBT pipeline, the @lock and command parsers, the database loaders, and
the player-authentication, comsys, and @mail subsystems.  Several of the
fixes close player-reachable crashes and denial-of-service conditions;
others close out-of-bounds reads/writes that could be triggered by a
corrupt, migrated, or maliciously crafted database file.  Sites are
tracked in docs/survey-*.md.

## New Softcode Functions

 - `vwidth()` — the visible display width of a string, accounting for
   color codes and wide/zero-width characters (the column count `wrap()`
   and the alignment functions actually use).
 - `cachestats()` — report attribute-cache statistics (size, hit/miss
   counts, queue depth) for tuning the tiered storage cache.

## Date and Time Parsing

 - `ParseDate` has been replaced by a unified Ragel `-G2` scanner feeding
   a recursive-descent parser, giving consistent handling of the many
   accepted date/time formats across the time-parsing surface
   (`convtime()`, `@convtime`, and friends).
 - Out-of-range years are now rejected rather than silently wrapped, and
   `do_convtime` no longer overflows on extreme year values. (#715)
 - A `mux_min(int, int)` size_t truncation that could make `ParseDate`
   fail outright was fixed, and a native fuzz/boundary harness was added.

## Tiered Storage and Caching

 - Stage 1 of the tiered storage cache: a configurable in-RAM attribute
   cache with a tunable size and depth-preload, in front of the SQLite
   backend.
 - Object-affinity speculative prefetch on a cache miss warms related
   attributes before they are asked for.
 - A write-behind cache with pinning and tombstones, plus batched,
   demand-driven SQLite writes, removes per-operation write latency from
   the hot path; `cachestats()` exposes the counters.

## Security and Robustness Fixes

 - Integer division/remainder of the most-negative 64-bit value by -1
   (`idiv`/`mod`/`remainder`/`floordiv`), and division by zero, no longer
   raise SIGFPE and crash the server.  Both the interpreter and the JIT-
   compiled fast paths are guarded.  This was a player-reachable
   denial-of-service. (#805, #811)
 - A deeply nested `@lock` key (for example, several hundred `!` operators)
   no longer overflows the C stack and crashes the server.  The lock parser
   now bounds its recursion depth, and its scratch buffer is no longer
   stack-allocated.  Any player able to `@lock` an object they own could
   trigger this. (#839)
 - The flatfile and SQLite database loaders now validate the dbrefs,
   attribute numbers, message numbers, and lock expressions they read.  A
   corrupt or crafted database can no longer drive an out-of-bounds write,
   an out-of-bounds read, an unbounded recursion, or a runaway allocation
   while loading objects, attributes, locks, @mail, or comsys channels.
   (#806, #807, #808, #810, #841, #843)
 - Logging in as a player whose stored password uses a hash method the
   local C library's `crypt()` cannot compute (for example, a `$6$`
   SHA-512 password database moved to a platform without it) no longer
   crashes the server; authentication now fails closed. (#842)
 - The just-in-time translator's instruction-emit, code-cache
   reconstruction, and Lua-bytecode paths now bound every buffer write and
   index, closing several out-of-bounds writes/reads reachable under code-
   buffer pressure or from a malformed compiled-code cache entry.
   (#830, #831, #832, #833)
 - The softcode expression (`[...]`) parser now caps its recursion depth,
   matching the evaluator, so pathologically nested input cannot overflow
   the stack on platforms with a small default stack size. (#840)
 - `justify()` no longer reserves a ~1.25 MB stack frame. (#818)
 - `scramble()` and `shuffle()` no longer overflow a stack buffer on large
   input.  Their Fisher-Yates index arrays were sized `LBUF_SIZE/2` while the
   grapheme-cluster / word count can reach `LBUF_SIZE`, so any player could
   smash the stack with a single ~32 KB argument.  Both arrays are now sized
   to `LBUF_SIZE`. (#845)
 - `examine` and the `flags()` softcode function no longer overflow a stack
   buffer when decoding attribute flags.  `decode_attr_flags()` can emit up
   to `NUM_ATTRIBUTE_CODES` letters plus a NUL, but two callers gave it an
   11-byte buffer; both now match the documented `NUM_ATTRIBUTE_CODES+1`
   contract.  Reachable by setting enough attribute flags on a readable
   object. (#846)
 - `@reference` and absolute named-reference lookups no longer read past the
   end of a buffer.  Both used `snprintf`'s return value (the length it would
   have written) directly as a copy/compare length; on truncation of a long
   reference name that exceeded the buffer, yielding an out-of-bounds read —
   and for `@reference`, the adjacent heap bytes could be stored and echoed
   back via `@reference/list`.  The length is now clamped to what was
   actually written. (#847)
 - `@cron` field and step parsing no longer accumulates digits into a signed
   `int` without bound; an over-long numeric field could overflow `int`
   (undefined behavior).  Parsing now bails once the value exceeds the field
   range. (#848)
 - `index()` no longer reads the byte preceding its argument buffer when an
   item begins at the delimiter (e.g. `index(|,|,1,1)`); the trailing-space
   trim now guards before decrementing the scan pointer. (#849)

## Softcode Correctness Fixes

A correctness sweep of the softcode function library, evaluator, and lock
and wildcard semantics (tracked in docs/survey-correctness-pass-2026-06.md)
found the following behavioral bugs:

 - `xor()` now tests the truthiness of each argument on its full 64-bit
   value, matching `and()`/`or()`/`lxor()`.  It had narrowed each argument
   to a 32-bit `int` first, so a non-zero value whose low 32 bits were zero
   (e.g. `xor(4294967296)`) was wrongly treated as false — and disagreed
   with its own list form `lxor()` on identical input. (#850)
 - `wrapcolumns()` no longer drops a character on every hard (no-space)
   line break.  The character at the break column was overwritten with a
   NUL and skipped; e.g. `wrapcolumns(abcdefghij,4,1)` lost the `e` and `j`.
   Each wrapped segment is now copied out with its own terminator so no
   input character is consumed by the break. (#851)
 - `step()` now evaluates the attribute as the object that owns it (like
   `map()`/`mix()`/`foreach()`), not as the calling executor, so `%!`/`me`
   and permission checks inside the stepped attribute resolve to the
   attribute's object.  This is a behavior change for `step()` callers that
   relied on the previous (inconsistent) identity. (#852)
 - `tr()` now requires its documented three arguments.  It was registered
   with a one-argument minimum, so `tr(abc)` reached the body and
   dereferenced the unallocated `<find>`/`<replace>` arguments; it now
   returns an argument-count error like its siblings. (#853)
 - `unique()` now honors its documented `<sorttype>` argument, which had
   been ignored (every comparison was a literal `strcmp`).  It uses the same
   type codes as `sort()` — `a` (default), `i` case-insensitive, `n`
   integer, `f` floating-point, `d` dbref, `u`/`c` Unicode — so e.g.
   `unique(1 2 2.0 3, f)` is `1 2 3` and `unique(a A b a, i)` is `a b`.
   The bogus `w=word` code (which exists in no related server) was removed
   from the help; an absent or unrecognized type remains a literal compare,
   so existing calls are unchanged. (#854)

## Command Correctness Fixes

A correctness sweep of the command-side verb handlers (tracked in
docs/survey-cmd-correctness-pass-2026-06.md):

 - `@clone/cost` on an exit now enforces the same "you must control your
   current location" rule as a plain `@clone` of an exit.  The locality
   check lived only on the non-`/cost` path, so `@clone/cost <exit>=<n>`
   let a builder splice a cloned exit into a room they do not control. (#855)
 - The `@mark`/`@mark_all`/`@apply_marked` "DB cleaning is enabled" refusal
   now points at the real command `@mark_all/clear` instead of the
   non-existent `@unmark_all` (which produced a "Huh?"). (#856)
 - `@ps <object>` now lists the queue of a controlled object owned by
   another player.  A residual owner filter (absent from the sibling
   `@halt`) made it report nothing for, e.g., a wizard inspecting an object
   they had `@chown`ed away. (#857)
 - `whisper "<quoted name>"=...` now applies the same too-far-away / not-
   connected filter as the unquoted form, so the sender no longer gets a
   success confirmation paired with a delivery error (and `A_LASTWHISPER`
   is not polluted with an unreachable target).  A related quoted-name
   path that could loop without advancing the parser was also fixed. (#858)
 - `@flag/remove` with an unknown or empty flag name now reports an error
   instead of silently doing nothing, matching the other flag-name failure
   paths. (#859)
 - The `report` help now says 4-hour segments, matching the code (the
   bucket size was changed to four hours but the help still said eight).
   (#860)

## JIT / DBT Engine

 - Numerous JIT-vs-interpreter result divergences were corrected so that
   JIT-compiled softcode produces byte-identical results to the
   interpreter: the compile-time folds of `t()`/`not()` on fractional-zero
   and whitespace inputs (#824); folds of `bound()` and `comp()` (#824);
   float function results fed into integer operations no longer truncate
   (#826); `trunc()` rounds toward zero (#827); `mod()` of negative
   operands is floor-mod (#828); and float `add()`/`sub()` use the same
   error-compensated summation as the interpreter (#829).
 - Tier-2 "blob" math now matches the interpreter for list reductions,
   `lnum()`/`space()` edge cases, and `ladd()`; `isdbref()` is handled by
   the engine; and `ladd()` is re-enabled with full parity.
   (#812, #813, #814, #815)
 - The RV64 Tier-2 environment gained a real `.bss`, static `.data`, and a
   guest heap, enabling more functions to run in compiled code.
 - The DBT now reclaims its x86-64 translation buffer when it nears full,
   so a long-running server no longer silently degrades JIT-compiled
   attributes back to the interpreter. (#834)
 - AArch64 DBT code generation fixes: `LOAD`/`STORE` with a zero base
   register and a nonzero immediate computed the wrong address; scratch-
   register clobbers with `x0` operands and an inverted conditional-select
   produced wrong results; and division by zero returned the wrong value.
   (#804, #809) (AArch64 is a non-default backend.)
 - More functions now run in JIT-compiled code with verified interpreter
   parity: `ldelete()` and `wordpos()` are re-enabled in Tier 2 with
   correct word-list / character-position semantics (#768); `ulambda()`
   bodies are routed through the evaluator so they compile (#718); and
   runtime-argument floating-point arithmetic is handled via the Tier-2
   blob (#778).
 - Further JIT result divergences were closed: `pos()` returns `#-1` (not
   `0`) when the substring is not found (#770); `ljust()`/`rjust()`/
   `center()` truncate when the width is smaller than the content (#772);
   multi-character `delim`/`osep` arguments fall back to the interpreter
   in the functions that mishandled them (#768, #782); empty list elements
   now survive `split_token` (#789); and COLOR-encoded output is
   byte-exact against the interpreter (#785, #787).
 - The JIT now reclaims its per-VM code arena on recompile instead of
   leaking it, keeps its arena registry and cursor `thread_local`, and
   tightens ECALL context isolation.
 - DBT JIT is now enabled on Apple Silicon (arm64 macOS).
 - The persistent (SQLite) compiled-code cache no longer serves stale
   entries.  Its staleness key folded in the hand-maintained tier-1
   compiler version and the Tier-2 blob, but not the tier-1 codegen
   itself, so a codegen change without a manual version bump could keep an
   old compiled program — including one that evaluated to the wrong (e.g.
   empty) result — matching and being served across an upgrade.  The cache
   key now also includes the engine build stamp, so a rebuild always
   invalidates previously persisted entries; and plain literal command
   text (with no function calls) is no longer compiled or cached, since
   the JIT adds nothing there.  (#844)

## Wildcard and String Matching

 - `?` in a wildcard pattern now matches one whole UTF-8 character rather
   than one byte, so `strmatch(café,????)` matches as expected. (#835)
 - Case-insensitive wildcard matching now folds non-ASCII letters (É/é,
   Ñ/ñ, …) from either side, in both the non-capturing matcher (`strmatch`,
   name/attribute/channel matching) and the capturing matcher used by
   `$`-commands and `^`-listens, while preserving original-case captures.
   (#836, #837)
 - A `?` immediately following a `*` no longer splits a multi-byte
   character across capture registers. (#838)
 - `accent()` with the `E`/`e` plus macron form now returns the correct
   character. (#816)

## Networking

This release brings a large hardening pass over the GANL networking stack
and the telnet / WebSocket / DNS protocol surface.

 - Site-ban bypass fixes: IPv4-mapped IPv6 source addresses are now
   canonicalized before site-rule matching, and subnet containment with a
   shared base/end address is computed correctly, so an IPv6-presented
   client can no longer slip past an IPv4 site ban. (#799, #800)
 - The `epoll` engine now handles the `epoll_wait()` error path (EINTR
   retry; real errors surfaced) instead of spinning, and completes the
   sibling error placeholders in event processing. (#791)
 - Reverse-DNS hostnames from the resolver slave are sanitized, the slave
   protocol buffers are bounded, and a purely numeric address can no
   longer pose as a resolved hostname. (#801)
 - The connection-handle-to-descriptor narrowing is guarded against
   truncation (#790), the descriptor re-entrancy guard is now state-based
   rather than reason-based (#802), and DESC teardown paths are hardened
   against stale handle mappings.
 - WebSocket: RFC 6455 conformance hardening (CLOSE / fragment-state / RSV
   / UTF-8 / 64-bit length / control-frame rules); a zero-payload frame
   ending exactly at a read boundary is now dispatched; the handshake flag
   is cleared before processing; and a Windows-IOCP double-free of per-I/O
   data on an immediate `WSASend`/`WSARecv` failure is fixed. (#792, #796)
 - Telnet: an IAC-encoding buffer overflow is fixed, the subnegotiation
   buffer is decoupled from `SBUF_SIZE`, parser limits are bounded, and
   descriptor field copies are clamped.  A one-byte stack overflow in the
   `slave.cpp` query buffer, and decimal-overflow / undefined-shift /
   digit-offset bugs in the `DecodeN` IPv4 parser, are fixed.
 - New negotiation support: configurable STARTTLS offers, NEW-ENVIRON
   parsing, CHARSET REQUEST list parsing, ANSI/MXP capability handling,
   and an OpenSSL key-password callback; an SSL session use-after-free and
   an unhandled `read()` EOF are fixed.  Config-file site rules are loaded
   through the driver bridge on demand. (#793, #797, #803)
 - The `sqlslave` helper now surfaces connection/query failures instead of
   dropping them, and ref-count races and buffer-ownership bugs are fixed.

## Engine and Database

 - `@dolist/now` runs multi-command bodies and honors `@break`, and inline
   command lists support `;|` piping. (#765, #788)
 - Comsys channels and @mail created in-game now survive a warm boot, and
   are cleared correctly on a forced game load. (#783)
 - Flatfile export no longer silently drops per-attribute owner and flags,
   and the SQLite import path is mistake-proofed against importing into a
   live database. (#766)
 - `wrap()` truecolor width is fixed; grapheme clusters are no longer split
   on interior color codes; and width / `strdistance` are cluster-aware for
   ZWJ emoji. (#716, #787)
 - SQLite backend: column reads are null-guarded, code-cache blobs are
   validated and the statement reset on failure, and the
   reset/rollback/checkpoint paths are corrected.

## Memory Safety and Reliability

 - A large RAII migration: ~75 `atr_get`/`atr_pget` sites and ~150
   `alloc_lbuf`/`free_lbuf` sites were converted to owning `LBuf` handles
   (`LBuf::adopt`, `LBufPtr`), removing manual free paths that could leak
   on an error return. (#717)
 - All static scratch buffers are now `thread_local`, and the reference
   counts across the comsys, @mail, lua, and exp3 modules — and the
   platform layer — are atomic.
 - The Lua undumper caps its `read_size()` varint length to prevent a
   `size_t` overflow, and validates compiled-code-cache blobs before use.

## Platform and Build

 - macOS arm64 build and test-rig support; the UTF-8 DFA tables were
   regenerated and the table-generator toolchain fixed on macOS.
 - Restart and file-descriptor handling hardened: `close_range`/`closefrom`
   in the boot-helper fast path, the real `rlim_cur` reported, and
   `PanicRestart` bounds its argv by argc and uses `execv`.
 - Generated-file safeguards: a pre-commit hook plus read-only Ragel output
   guard against hand-editing generated sources.
 - The long-dead `muxsvc/` Windows service stub was removed.

## Clients

 - TitanFugue gained interactive keyboard input for `read()`/`tfread()`
   (#758, #759, #760), a tokenized status-format-var cache (#761), an
   `nlog()` counter, and better Hydra reconnect / error diagnostics.
 - Credential storage is hardened across the console and Win32 GUI clients;
   web-client world passwords were moved out of localStorage; and the
   WorldBuilder gained TLS verification, attribute-escaping fixes, and
   expanded softcode danger checks.

## Other Fixes

 - `version()` no longer returns an empty string. (#817)

# Changes in 2.14.0.7 (2026-APR-03):

## New Softcode Functions

 - `graphemes()` — explode a string into its individual grapheme
   clusters as a space-delimited list.
 - `tr()` upgraded to grapheme-cluster-to-grapheme-cluster mapping.
   Previously operated on individual bytes; now correctly handles
   multi-byte grapheme clusters in both the source and replacement
   lists.
 - `butlast()` — return all but the last element of a list. Symmetric
   complement to `rest()`.
 - `zip()` — interleave two lists element-by-element without applying
   a function. `zip(a b c, 1 2 3)` produces `a 1 b 2 c 3`.
 - `posn()` — find the Nth occurrence of a substring within a string.
   Generalizes `pos()` which always returns the first match.
 - `wordstart()` and `wordend()` — return the grapheme offset of the
   start or end of the Nth word in a string.
 - `lxor()` — boolean parity (XOR) reduction across a list. Returns 1
   if an odd number of list elements are true.
 - `lband()`, `lbor()`, `lbxor()` — bitwise AND, OR, and XOR
   reductions across a list of integers. 64-bit arithmetic.
 - `limath()` — 64-bit integer list reduction with a user-specified
   operator (+, -, *, /, %, min, max, band, bor, bxor). Generalizes
   `lmath()` to the integer domain.
 - `strsort()` and `strunique()` — sort and deduplicate at the
   grapheme-cluster level. Operate on individual grapheme clusters
   within a string, not on list words.
 - `strunion()`, `strdiff()`, `strinter()` — grapheme-cluster-level
   set union, difference, and intersection. Treat each grapheme
   cluster as a set element.
 - `land()`, `lor()`, `lxor()` now document empty-list identity
   semantics: `land()` returns 1, `lor()` returns 0, `lxor()` returns
   0 on an empty list.
 - `cwho()`, `channels()`, `chanusers()`, `maillist()` now support
   offset/limit pagination for large result sets.

## Routing System

 - New room-to-room routing engine with four phases:
   - Phase 1: Static unconditional next-hop tables built by
     `@route/set`. `route()` and `routepath()` query functions.
   - Phase 2: Per-zone routing tables with cross-zone gateway
     selection via a meta-table.
   - Phase 3: Lock-validated routing — exit locks are checked at
     query time so locked paths are excluded from results.
   - Phase 4: `@walk` and `@patrol` NPC movement primitives. `@walk`
     moves an object along a computed route; `@patrol` cycles an
     object through a list of waypoints indefinitely.

## DBT Multi-Platform Backends

 - The dynamic binary translator has been refactored into pluggable
   platform backends with a common host-abstraction layer
   (`dbt_host.h`, `dbt_internal.h`, `dbt_jit_mem.h`).
 - x86-64 SysV backend (`dbt_x64_sysv.cpp`) extracted from the
   monolithic `dbt.cpp` — the existing Linux/FreeBSD/macOS path.
 - x86-64 Win64 backend (`dbt_x64_win64.cpp`) — Windows calling
   convention (RCX/RDX/R8/R9, shadow space, non-volatile XMM6-15).
   JIT is now enabled in the Windows build.
 - AArch64 AAPCS64 backend (`dbt_a64_sysv.cpp`) — ARM64 code
   generation with instruction fusion (Stage 7), superblock formation
   (Stage 3), and inline CALL (Stage 5). I-cache flush via
   `__builtin___clear_cache`.
 - `JIT_COMPILER_VERSION` added to the SQLite code cache key so that
   backend changes automatically invalidate stale cached blobs.
 - Platform dispatch is compile-time; `--disable-jit` builds cleanly
   stub all backend entry points.

## JIT Compiler Improvements

 - Peephole optimization pass: redundant load-after-store elimination,
   identity arithmetic removal, and dead-code cleanup.
 - Superblock optimization pass: merge straight-line basic blocks
   across unconditional edges to reduce branch overhead. Runs before
   SSA construction to avoid PHI complications.
 - Native HIR lowering for `log(value, base)` when the base is a
   compile-time constant — avoids ECALL overhead for common cases
   like `log(x, 2)` and `log(x, 10)`.
 - Re-enabled JIT fast paths for 12 string/list functions with full
   interpreter parity: `rest()`, `last()`, `squish()`, `elements()`,
   `remove()`, `edit()`, `replace()`, `insert()`, `splice()`,
   `log()`, and the trigonometric family (`sin`, `cos`, `tan`, `asin`,
   `acos`, `atan`, `atan2`) with angle-unit (degree/radian/grad)
   support.
 - ITOA/FTOA coercion for non-string ECALL arguments in `hir_lower`.
   Functions receiving numeric HIR values that expect string fargs now
   get an automatic coercion node instead of garbage output.

## JIT Bug Fixes

 - Fix `cand()` result handling — JIT was returning the branch
   condition instead of the final evaluated value when stored as an
   attribute and triggered.
 - Fix `cat()` dropping arguments when lowered as ECALL instead of
   STRCAT.
 - Fix `MEMBER` and `ROUND` constant folding producing incorrect
   results.
 - Fix arithmetic lowering to match interpreter semantics for
   floating-point boundary cases.
 - Disable JIT float EQ/NE lowering — IEEE 754 equality semantics
   differ between the DBT fast path and the interpreter's string
   comparison. Falls through to ECALL.
 - Disable Tier 2 JIT for `remove()` and `round()` pending full
   parity audit.
 - Fix `splice()` to use color-stripped comparison, matching the
   interpreter's behavior when ANSI color codes are present.

## Hardening and Reliability

 - All signal handlers are now async-signal-safe. Fatal signal
   handlers (`SIGSEGV`, `SIGBUS`, `SIGFPE`, `SIGILL`) use only
   `write()` and `_exit()`. `SIGHUP`, `SIGUSR1`, `SIGUSR2` set
   atomic flags that are checked in the main event loop.
 - Restart-file loading hardened: path traversal rejected, file size
   limited, descriptor range validated before `dup2`.
 - `ISOUTOFMEMORY` macro removed; each allocation site now has its
   own recovery path instead of a single global flag.
 - `g_dump_child_pid` fixed to prevent stale PID reuse after a failed
   `fork()` during `@dump`.
 - `PlayerNuke` guard added to prevent destruction of connected
   players.
 - Comsys `dbck()` false alarms fixed — channel consistency checks
   no longer flag valid channel state as corrupt.
 - Mail module false alarms fixed — mailbox validation no longer
   reports phantom inconsistencies on empty mailboxes.
 - Lua JIT: back-edge iteration budget added to prevent infinite loops
   from consuming unbounded CPU. Loops that exceed the budget bail to
   the Lua VM interpreter.

## Softcode Bug Fixes

 - Fix `split_words()` to handle non-space delimiters and empty input
   correctly. Previously returned a spurious empty element.

## Build System and Internals

 - `CPlatform` extracted from `modules.cpp` into `platform.cpp` for
   cleaner driver/engine separation.
 - `libmux.so` now builds with `-fvisibility=hidden`, reducing
   exported symbols from 665 to 351. Only the documented API surface
   is visible to engine.so and netmux.
 - `co_replace_at()` and `co_insert_at()` added to color_ops Ragel
   machine for ANSI-aware positional string replacement and insertion.
 - Duplicate help entries and stale dynhelp aliases removed.
 - Function alias table synced into JIT lookup after config load so
   that aliases defined in `mux.config` are JIT-eligible.
 - 917 smoke tests (up from 733 in 2.14.0.6). Systematic migration
   from SHA1-hash assertions to semantic assertions across 10 waves,
   exposing and fixing latent JIT parity bugs that opaque hashes were
   hiding.

# Changes in 2.14.0.6 (2026-MAR-26):

## JIT Compiler Improvements

 - Re-entrant JIT execution via shared heap DBT. Inner expressions
   reached through ECALL (e.g., `u()` bodies) now compile and execute
   in a persistent shared code heap with an independent DBT context.
 - Compile-time constant folding for 35+ functions: arithmetic (ADD,
   SUB, MUL, FDIV, IDIV, MOD, INC, DEC, ABS, SIGN, FLOOR, CEIL,
   TRUNC, ROUND, MAX, MIN, BOUND), comparison (EQ, NEQ, GT, GTE, LT,
   LTE, COMP), boolean (NOT, T), string (CAT, STRCAT, STRLEN, LCSTR,
   UCSTR, CAPSTR, REVERSE, ESCAPE, STRIPANSI, SQUISH, MID, POS,
   MEMBER, FIRST, REST, LAST, WORDS, EXTRACT, REPEAT, TRIM, EDIT,
   DELETE, RIGHT, ISNUM, ISINT, LPOS), and constants (PI, E, MUDNAME,
   VERSION). All use the same co_* Ragel or libmux implementations as
   the runtime evaluator — semantics-matched by construction.
 - STRLEN constant fold uses grapheme cluster counting (co_cluster_count)
   to match the runtime fun_strlen behavior. MID and DELETE use
   co_mid_cluster and co_delete_cluster respectively.
 - Code quality metrics in jitstats(): code_bytes (total/max),
   hir_insns (total/max), spills (register allocator spill count).
 - 50 JIT/AST parity tests comparing try_fold results against
   asteval() for all foldable functions.
 - JIT coverage measurement tests validating eval_attempts,
   eval_handled, compile_ok, and folded counters.

## JIT Bug Fixes

 - Fix silent memory corruption on string pool, fargs pool, and code
   size overflow. Pool overflow now sets a `pool_exhausted` flag and
   bails to the AST evaluator instead of using address 0.
 - Fix shared heap cache staleness: cached entries now track inline
   dependencies and validate via attr_mod_count on lookup. Stale
   entries from modified attribute bodies are evicted and recompiled.
 - Fix TRIM constant fold for multi-character patterns. Single-char
   patterns use co_trim; multi-char patterns fall through to the
   runtime co_trim_pattern path.
 - Fix DUMP_HIR crash from uninitialized block_first/block_last
   arrays. Phase 1 dump called hir_dump before hir_build_cfg computed
   block ranges.
 - Skip tier2_install for constant-folded programs (needs_jit=false).
   64% of compiled programs never touch the DBT — the 132KB blob copy
   was wasted for them.

## Performance

 - Eliminate 132KB tier2_install memcpy from compile_expression().
   The compilation pipeline never reads the blob region; callers that
   need it for runtime install it afterward.
 - Use tier2_reset_writable() in persistent VM prepare_run() instead
   of full tier2_install. Code and rodata are immutable after
   ensure_dbt() installs them once.
 - Disable WAL auto-checkpoint for SQLite. The WAL accumulates writes
   without fsync during normal operation; explicit checkpoint at @dump
   and shutdown handles persistence. Eliminates the 48% fsync
   bottleneck from code cache writes.
 - Add ASCII fast path to string_prefix(), string_compare(), and
   mux_stricmp(). Object name matching and command dispatch skip the
   full Unicode mux_tolower state machine for ASCII characters (<0x80),
   using a direct table lookup instead.
 - Remove rvbench from smoke suite — benchmarking tool was consuming
   86% of test runtime with no correctness assertions.

## Other

 - Native HIR handlers for default(), edefault(), localize(), letq().
 - mux_IPlatform COM interface replaces platform #ifdefs in signal
   handler and driver initialization.
 - WebSocket GameSession transport design and scaffolding.
 - Unicode collation fixes ported from libutf: pairs DFA, NFC
   tiebreaker, root collation.
 - Mail expiration, @dbclean, vlimit config parameter.
 - LBUF_SIZE increased from 8000 to 32768 with pool-backed LBuf RAII.

# Major changes that may affect performance and require softcode tweaks:

 - The server is now split into three shared objects: `libmux.so`
   (core types and utilities), `engine.so` (game engine loaded as a
   COM module), and `netmux` (network driver). The engine communicates
   with the driver exclusively through COM interfaces. This is the
   foundation for future process isolation.
 - The softcode expression evaluator has been replaced with an
   AST-based parser. Expressions are tokenized by a Ragel-generated
   scanner, parsed into an AST, and cached in an LRU cache. All
   %-substitutions, `##`/`#@`/`#$` tokens, and NOEVAL constructs
   (iter, switch, if/ifelse, cand/cor) are handled natively. The
   classic parser has been deleted.
 - Embedded Lua 5.4 scripting engine with sandboxed execution, bytecode
   cache, and `mux.*` bridge API. `@lua` command, `lua()` and
   `luacall()` softcode functions.
 - JIT compiler for softcode expressions: AST → HIR → SSA → optimize →
   RV64 codegen → x86-64 dynamic binary translation. Tier 2 blob with
   50+ pre-compiled native intrinsics. Optional (`--enable-jit`).
 - Lua JIT compiler: Lua bytecode compiled through the same HIR/SSA/DBT
   pipeline. 83 opcodes supported including table operations, bitwise
   ops, generic for-loops, upvalues, and ECALL back to Lua VM.
 - SQLite is now the always-on storage backend. All object metadata,
   attributes, comsys channels, and @mail are stored in a single SQLite
   database with write-through on every mutation. `@dump` performs a
   WAL checkpoint only — no flatfile serialization, no fork. Crash
   durability is immediate; no data is lost between dump cycles.
 - `@search` for simple cases (owner, type, zone, parent, flags) routes
   to indexed SQL queries — O(log n) instead of linear scan.
 - Unicode updated from 10.0 to 16.0. All attribute values are
   NFC-normalized at storage time. String functions use grapheme cluster
   indexing (UAX #29) instead of codepoint counting.
 - Unicode collation (UCA/DUCET) is the default sort order. `sort()`
   and set functions (`setunion`, `setinter`, `setdiff`) use
   locale-correct Unicode comparison. A case-insensitive collation sort
   type is also available.
 - CJK width-aware string operations: `center()`, `ljust()`, `rjust()`,
   `columns()` respect double-width characters.
 - The `have_comsys` and `have_mailer` config options have been removed;
   comsys and @mail are always present.
 - The MEMORY_BASED build option has been removed; SQLite is the only
   storage backend.
 - Reworked networking to support non-blocking SSL sockets.
 - Require PCRE to be installed instead of using a static, private
   version.
 - Updated regular expression engine from PCRE to PCRE2
   - Improved performance with Just-In-Time compilation
   - Better Unicode support
   - Modern API with improved memory management
 - GANL networking is now mandatory; replaces legacy select-based I/O
   with event-driven architecture using epoll (Linux), kqueue (BSD),
   and IOCP (Windows).
 - SSL support is always enabled; OpenSSL is required on Unix, Schannel
   on Windows. The --enable-ssl configure option has been removed.
 - The `safer_iter` config option allows disabling `##` itext
   substitution in iter()/list() for games that use `##` in attribute
   contents (#688).
 - `@listen` `%0` now retains Unicode typographic (fancy) quotes.
   Pattern matching uses normalized ASCII quotes, but capture is from
   the original text. Applies to both `@listen` and `^-listen`.
 - Replaced Mersenne Twister (std::mt19937) with PCG-XSL-RR-128/64
   (pcg64). 32 bytes of state replaces 2496 bytes. Seeded from
   /dev/urandom with unbiased rejection sampling for bounded output.

# Feature Additions:

## Protocols

 - MSSP (Mud Server Status Protocol, telnet option 70). Structured
   key-value data sent to MU* directory crawlers: NAME, PLAYERS,
   UPTIME, PORT, CODEBASE, FAMILY.
 - GMCP (Generic MUD Communication Protocol, telnet option 201). Full
   protocol negotiation. Inbound GMCP packets fire the A_GMCP attribute
   with %0=package, %1=json. `gmcp()` softcode function sends GMCP
   frames to players.
 - WebSocket support (RFC 6455) with same-port auto-detection and
   `wss://` (WebSocket over TLS) via deferred protocol detection.
 - Connection logging: SQLite `connlog` table records connect/
   disconnect events with timestamps, IPs, and player dbrefs.
   `connlog()` and `addrlog()` query functions.

## Commands

 - `@protect[/add]`, `@protect/del`, `@protect/list`, `@protect/alias`,
   `@protect/unalias`, `@protect/all` — player name reservation system.
   A_PROTECTNAME attribute, `max_name_protect` config parameter.
 - `@cron`/`@crondel`/`@crontab` — scheduled attribute triggers using
   5-field Unix cron syntax. Vixie-style computed next-fire-time
   scheduling integrates with the scheduler — no polling loop. Supports
   ranges, lists, steps, and month/day-of-week names. DOM/DOW
   OR-semantics per Vixie cron. In-memory, not persisted (use
   `@startup` to recreate entries across restarts).
 - `@include` with `/nobreak`, `/localize`, `/clearregs` switches.
   Include the contents of an attribute in the current command stream.
 - `@lua` command for server-side Lua 5.4 scripting.
 - `@chatformat` — per-player channel message formatting attribute.
   Evaluated with %0=channel name, %1=formatted message, %2=sender
   dbref. Zero overhead when not used.
 - `@object/lockname` indirect lock syntax (#702).
 - `@mail/unsafe`, `@mail/edit` switches.

## Functions — New

 - `benchmark(<expr>, <iterations>)` — benchmark expression evaluation
   with monotonic clock. 10000 iteration cap.
 - `lua()` and `luacall()` — evaluate Lua code from softcode.
 - `gmcp(<dbref>, <package>, <json>)` — send GMCP frame to a player.
 - `letq()` — scoped temporary registers.
 - `sortkey()` — custom sort-key evaluation.
 - `reglattr()` and `reglattrp()` — regex attribute matching.
 - `regrep()` and `regrepi()` — regex attribute value search (PCRE2).
 - `lockencode()` and `lockdecode()` — lock serialization.
 - `dynhelp()` — dynamic help from object attributes.
 - `mailsend()` — send mail from softcode.
 - `strdistance()` — Levenshtein edit distance.
 - `url_escape()` and `url_unescape()` — RFC 3986.
 - `printf()` — formatted output with ANSI-aware field widths.
 - `encode64()`, `decode64()`, `hmac()` — cryptographic functions.
 - `isjson()`, `json()`, `json_query()`, `json_mod()` — JSON.
 - `isalpha()`, `isdigit()`, `isupper()`, `islower()`, `ispunct()`,
   `isspace()`, `isword()` — Unicode character classification.
 - `nsemit()`, `nspemit()`, `nsoemit()`, `nsremit()` — nospoof emit
   family (always prepend `[Name(#dbref)]` header).
 - `prompt()` — send telnet GA-terminated prompt to a player.
 - `asteval()` — evaluate an expression using the AST evaluator.
 - `astbench()` — head-to-head AST vs JIT benchmarking.
 - `jitstats()` — JIT compiler statistics.
 - `sandbox(<function-list>, <expression>)` — evaluate with restricted
   function set.

## Functions — PennMUSH Feature Adoption

 - `mean()`, `median()`, `stddev()` — statistical functions.
 - `bound()` — clamp a value to a range.
 - `unique()` — remove duplicates from a list.
 - `linsert()`, `lreplace()` — list insert/replace by position.
 - `strdelete()`, `strinsert()`, `strreplace()` — string surgery.
 - `unsetq()` and `listq()` — register management.
 - `ncon()`, `nexits()`, `nplayers()`, `nthings()` — content counts.
 - `lplayers()`, `lthings()` — typed content lists.
 - `firstof()`, `strfirstof()` — short-circuit first non-empty.
 - `allof()`, `strallof()` — short-circuit collect all non-empty.
 - `#lambda` anonymous inline attributes for filter/map operations.
 - `cmogrifier()` — query channel mogrifier object.

## Functions — RhostMUSH Feature Adoption

 - `between()` — range testing.
 - `delextract()` — delete range of elements from a list.
 - `garble()` — garble text by percentage.
 - `caplist()` — title-case with smart article/conjunction handling.
 - `moon()` — moon phase / illumination percentage.
 - `soundex()`, `soundlike()` — phonetic fuzzy name matching.
 - `while()` — iterate while condition is true.
 - `crc32obj()` — CRC32 checksum across all object attributes.
 - `wrapcolumns()` — multi-column text wrapping.
 - `subnetmatch()` — IP subnet membership test.
 - `mapsql()` — map SQL result rows through softcode (wizard-only).

## Functions — Channel Query (PennMUSH-Compatible)

 - `cbuffer()` — channel buffer size.
 - `cdesc()` — channel description.
 - `cflags()` — channel flags or per-user flags.
 - `cmsgs()` — total message count.
 - `cowner()` — channel owner dbref.
 - `crecall()` — recall message history.
 - `cstatus()` — On/Off/Gag status for a player.
 - `cusers()` — subscriber count.

## Channel Mogrifiers

 - `MOGRIFY`BLOCK`, `MOGRIFY`MESSAGE`, `MOGRIFY`FORMAT`,
   `MOGRIFY`OVERRIDE`, `MOGRIFY`NOBUFFER` — per-channel message
   transformation hooks on the mogrifier object.

## Other Features

 - Update to Unicode 16.0.
 - `chr()` and `ord()` support the full Unicode range.
 - `zchildren()`, `zexits()`, `zrooms()`, `zthings()` zone listing
   functions (#624).
 - `zfun()` now accepts `obj/attr` syntax like `u()` (#624).
 - `citer()` character iterator function (#555).
 - `switchall()` and `caseall()` functions (#528).
 - `lrest()` function to return all but the last word (#580).
 - `lmath()` generic list-math function (#553).
 - `malias()` softcode function for querying mail aliases.
 - Removed 99-member mail alias limit; uses `std::vector<dbref>`.
 - ALONE flag for rooms (#642).
 - TALKMODE flag for talk mode / dotty behaviour (#684).
 - `link_anywhere` power (#529).
 - `player_channels` config parameter to limit per-player channel
   membership (#517).
 - Support `#$` token substitution in `if()`/`ifelse()` (#560).
 - Optional delimiter argument to `channels()` (#678).
 - Support `::` escape for literal `:` in `$-command` and `^-listen`
   patterns (#662).
 - Store full recipient list in sender's `@mail/bcc` copy.

# Bug Fixes:

 - Fix SIGSEGV/SIGABRT on login timeout — `shutdownsock()` bypassed
   GANL, leaving stale handle mappings that caused use-after-free when
   GANL detected the dead fd.
 - Fix reverse DNS slave: strip trailing newline from input before
   calling `getaddrinfo()`. Latent since 2012; activated when GANL
   switched to stream pipes.
 - Fix whisper bugs: "to far" typo, `A_LASTWHISPER` not saved for
   quoted names with spaces, bare `w` silently returning.
 - Fix `sqlite_sync_comsys` failing on orphaned channel aliases.
 - Fix Backup script excluding distribution help files.
 - Fix @restart hang and connection drop in the GANL adapter — the
   descriptor handoff across exec now correctly preserves all active
   connections.
 - Fix GANL pure virtual call on connection teardown during shutdown —
   the socket object could be destroyed while an async callback was
   still pending.
 - Fix GANL QUIT double-free — route disconnect through
   ganl_close_connection instead of destroying the socket directly.
 - @npemit now refers to @pemit/noeval.
 - pose now documents /noeval switch.
 - Don't notify permission denied with @edit when QUIET.
 - Fixed strncpy() corner case in @hook.
 - Fixed fun_cwho(,all) command to return all objects and players
   associated with the channel, ensuring it behaves as documented.
 - Modified home command behavior to disregard the command if the player
   is already at home, and to suppress public announcements in BLIND
   locations.
 - Fixed several network and SSL-related issues: added defensive null
   checks, corrected iterator handling, improved SSL state transitions,
   and fixed a descriptor management bug that could remove the wrong
   descriptor when a player has multiple connections.
 - Fixed a string ownership bug in updated muxcli.cpp (introduced in
   2.13.0.5). Neither side persisted the value. Serious.
 - Fix Reality Levels for exits, @descformat, and lcon() (#644, #645, #646).
   
 - Fix double-evaluation of reality level descriptions in @descformat
   (#610).
 - Always fire action attributes during quiet teleport (#674).
 - Suppress @enter and @leave for dark wizards (#525).
 - Fix HTML bright colors when CS_INTENSE is active (#659).
 - Suppress space-trimming in after() and before() when delimiter is
   explicit (#534).
 - Reject object names that exceed the MBUF_SIZE limit (#533).
 - Drain extra result sets after MySQL stored procedure queries (#693).
 - Return descriptive error from set() instead of bare #-1 (#543).
 - Fix objeval() leaking wizard privileges through locatable() (#687).
 - Report "Already set."/"Already cleared." for no-op @set/@power
   (#650).
 - Check VisibleLock (A_LVISIBLE) on exits (#573).
 - Fix @backup to return early when a dump is in progress (#612).
 - Ignore client CHARSET REQUEST when server REQUEST is pending
   (RFC 2066) (#664).
 - Strip outer braces from semicolon-separated queued commands (#620).
 - Fix splice() misalignment with leading/trailing spaces (#643).
 - Add CS_INTERP to @cpattr so arguments are evaluated (#665).
 - Fix @cset/header clearing to reset to default [ChannelName] (#670).
 - Fix squish() with multi-character separators.
 - Fix bugs in Poor Man's COM: infinite loop, delete[] misuse.
 - Short options were being parsed oddly.
 - Fix IPv6 subnet comparison: operator== compared array pointers
   instead of contents (always false); operator< didn't early-exit
   correctly. Also fix mux_sockaddr IPv6 memcmp using wrong size.
 - Fix subnet tree remove/reset: reset() discarded return value so
   @reset_site was a no-op; kContainedBy case deleted unrelated
   siblings; kEqual case didn't detach children before deletion.
 - Fix parse_to_lite reading past boundary when scanning for closing
   ')' inside bounded mux_exec calls.
 - Fix null handle crash in ModuleUnload when dlopen handle is NULL.

# Performance Enhancements:

 - JIT compiler for softcode: hot expressions are compiled to native
   x86-64 machine code via an RV64 intermediate representation. Tier 2
   blob provides 50+ pre-compiled native intrinsics for common string
   and math operations.
 - Lua JIT: Lua bytecode compiled through the same HIR/SSA/DBT
   pipeline as softcode. Eligible functions execute as native code.
 - AST parse cache (LRU, 1024 entries) eliminates re-parsing of
   frequently evaluated expressions.
 - Ragel-generated goto-driven scanner for expression tokenization.
 - Indexed @search via SQLite for owner, type, zone, parent, and flag
   queries.
 - Attribute cache preloading: built-in attributes (attrnum < 256) are
   bulk-loaded from SQLite on player connect and object move.
 - Replaced CHashTable with std::unordered_map throughout (vattr
   registry, function table, etc.).
 - Replaced qsort() with std::sort() in sort and set functions.
 - Replaced CTaskHeap with std::vector + STL heap algorithms.
 - Eliminated A_LIST attribute enumeration; replaced with direct SQLite
   queries and STL iteration context.

# Cosmetic Changes:

 - Increased trimmed name field length for WHO, DOING, and SESSION
   displays (from 16 to 31) and adjusted field widths to maintain proper
   alignment.
 - Show named empty folders in @mail/folder listing (#499).
 - Make channel name lookup case-insensitive (#681).
 - Allow @flag to rename over an alias for the same flag (#501).
 - Normalize smart quotes for @listen/^-listen/@filter pattern matching.
 - Remove UNINSPECTED from default stripped_flags (#626).

# Miscellaneous:

 - Three-layer build: libmux.so (core types/utilities), engine.so
   (game engine as COM module), netmux (network driver).
 - Source tree restructured: headers in `include/`, library sources in
   `lib/`, engine sources in `modules/engine/`, driver sources in
   `src/`, top-level autotools.
 - 12 server-provided COM interfaces bridge engine and driver:
   INotify, IObjectInfo, IAttributeAccess, IEvaluator, IPermissions,
   IMailDelivery, IHelpSystem, IGameEngine, IConnectionManager,
   IPlayerSession, ILog, IDriverControl.
 - engine.so uses `-fvisibility=hidden`; only COM front-door functions
   are exported.
 - Comsys module extraction: `modules/comsys/comsys_mod.cpp` provides
   channel management as a loadable COM module with its own SQLite
   connection.
 - Mail module extraction: `modules/mail/mail_mod.cpp` provides @mail
   read, flag, purge, folder, and malias operations as a loadable COM
   module.
 - game.cpp split into driver.cpp (network lifecycle) and engine.cpp
   (game logic). netcommon.cpp split into net.cpp (driver) and
   session.cpp (engine). interface.h restricted to driver files only.
 - Embedded Lua 5.4 with sandboxed execution environment and bytecode
   cache. `mux.*` bridge API provides access to server objects,
   attributes, and evaluation from Lua scripts.
 - Removed FiranMUX build.
 - Updated to C++17 standard.
 - Replaced acache_htab, attr_name_htab, channel_htab, desc_htab,
   descriptor_list, flags_htab, func_htab, fwdlist_htab, and 8
   additional CHashTable instances with std::unordered_map.
 - Concentrate #include files into externs.h.
 - Updated to autoconf v2.71 and improved build dependencies to prevent
   race conditions.
 - Implemented GANL @restart support: detach/adopt file descriptors
   across exec.
 - Ported @email SMTP client from raw sockets to GANL event-driven I/O.
 - Removed STARTTLS telnet negotiation code; GANL handles TLS natively.
 - Removed dead legacy networking code from bsd.cpp.
 - Decomposed bsd.cpp into focused translation units (netaddr.cpp,
   signals.cpp, sitemon.cpp, telnet.cpp).
 - Replaced command/text block queues with std::deque<std::string>.
 - Replaced CBitField internals with std::vector<bool>.
 - Replaced mux_alarm platform ifdefs with std::thread +
   std::condition_variable.
 - Replaced ReplaceFile/RemoveFile ifdefs with std::filesystem.
 - Replaced local-scope new[]/delete[] with std::vector.
 - Replaced std::mt19937 with PCG-XSL-RR-128/64 (pcg64).
 - Modernized mux_string class: std::vector, Rule of Five, API cleanup.
 - Replaced C-style casts with static_cast/reinterpret_cast across
   codebase.
 - Replaced ~317 flag/constant #defines with constexpr across headers.
 - Replaced custom integer types (INT8..INT64, UINT8..UINT64) with
   standard <cstdint> types.
 - Replaced getpagesize() ifdef cascade with sysconf(_SC_PAGESIZE).
 - Removed dead code: stale ifdefs, #if 0 blocks, unused declarations.
 - Returned to autoconf/automake build system.
 - Hardened Schannel TLS: EKU-aware cert selection, PEM support.
 - SQLite 3.49.1 amalgamation bundled for both Unix and Windows builds.
 - SQLite schema versioning with automatic migration (currently v7).
 - Comprehensive UTF-8 validation hardening across all string
   processing paths (decode, advance, truncate, collate, normalize).
 - NFC normalization pipeline: DFA-based Unicode property lookups,
   Canonical Combining Class tracking, Hangul algorithmic composition.
 - Grapheme cluster segmentation per UAX #29 for correct string
   indexing.
 - Unicode collation: DUCET tables generated via reproducible pipeline
   from allkeys.txt. DFA-based contraction lookup, sort key generation.
 - Omega converter freshened for all four server formats (T5X, T6H,
   P6H, R7H). Direct T5X-to-R7H path preserves full 24-bit color.
 - Removed CHashTable, CHashPage, CHashFile, IntArray, and legacy
   A_LIST machinery.
 - Removed dead MEMORY_BASED, SQLITE_STORAGE, USE_GANL preprocessor
   conditionals.
 - Removed deprecated stack subsystem.
 - Removed dead cache statistics counters.
 - Removed database compression feature.
 - Reproducible builds: removed build date/time/number injection.
   Version strings use only MUX_VERSION and MUX_RELEASE_DATE.
 - `dbconvert` supports `-C` and `-m` flags for comsys and mail
   flatfile import/export.
 - Remove SQLite calls from signal handlers. Write-through makes them
   unnecessary and they risk WAL corruption.
 - 537 smoke test cases across 184 test suites.
 - Help entries for all new commands and functions.
 - PennMUSH and RhostMUSH feature adoption documented in
   `docs/PENNMUSH-FEATURES.md` and `docs/RHOSTMUSH-FEATURES.md`.

# Changes in 2.14.0.5 (2026-MAR-23):

 - Lua JIT Phase 3 shipped: runtime type guards with string-to-numeric
   promotion at all arithmetic and comparison sites; XMM register cache
   for floating-point (6-slot LRU in XMM2–XMM7); native `HIR_STRCMP`
   for string comparisons; integer fast-path for Lua table access
   (`HIR_LUA_GETI` bypasses string marshalling); pinned array
   optimization for native memory access in numeric for-loops;
   persistent SQLite cache for compiled Lua programs.
 - v2 blob format: flat image layout with BSS support and extended blob
   region, replacing the ELF-based format.
 - Comsys softcode accessors: `chaninfo()`, `chanusers()`,
   `chanuser()`, `chanfind()` — query channel configuration, membership,
   per-user status, and reverse-lookup by partial name. `chaninfo()`
   includes access-check fields.
 - Mail softcode accessors: `mailcount()`, `mailstats()`, `maillist()`,
   `mailinfo()`, `mailflags()` — query folder counts, read/unread/clear
   statistics, message lists, per-message metadata, and flag strings.
 - Help text for all new comsys and mail accessor functions.
 - Fixed `@clist/full` display and added access-check fields to
   `chaninfo()`.
 - Fixed `iter()` body evaluation: was incorrectly using the noeval
   branch path instead of direct eval.
 - Added 2.13-compatible noeval branch evaluation mode for backward
   compatibility with existing softcode.
 - Converted walkdb object list, DBT cache, and DBT patches from
   custom containers to STL.
 - Fixed `size_t` loop variable warnings in DBT patch iteration.

# Changes in 2.14.0.4 (2026-MAR-21):

 - JIT Tier 3: cross-attribute `u()` inlining. The JIT compiler can now
   inline the body of helper attributes called via `u()` directly into
   the caller's compiled code, eliminating ECALL overhead for hot paths.
   Per-attribute `mod_count` column (schema v8) tracks mutations so
   compiled code is automatically invalidated when any inlined dependency
   changes. Dependency vectors are stored alongside compiled programs in
   the SQLite code cache.
 - JIT re-entrancy guard: nested `u()` calls that would recursively
   invoke the JIT compiler now fall back to the AST evaluator.
   Previously, each nested call spawned (and destroyed) a new DBT
   environment — correct but unnecessarily slow. This allows the
   compiler to do more work per compilation unit without risk of
   recursive re-entry.
 - JIT/SSA compiler fixes: fixed CFG hang when allocating merge blocks
   after body lowering; fixed SSA hang when attempting to inline bodies
   containing control flow; restricted `u()` inlining to literal
   `#dbref/attr` patterns and clamped extra arguments.
 - Replaced configurable `article_rule` with a Ragel -G2 scanner for
   `art()`. The new scanner is faster and handles edge cases (silent
   vowels, acronyms) without configuration.
 - Added `muxscript`: a headless script driver that boots the engine
   via COM, loads the database, and executes softcode from the command
   line or a script file. Supports `-p` flag for player identity
   selection and poll-based event loop for queue drain. Integrated into
   the autotools build system.
 - Fixed `stubslave` write path for non-blocking sockets: added proper
   `POLLOUT` handling to avoid deadlock; replaced busy-wait with
   `poll()` to fix 100% CPU spin in the main loop.
 - Fixed `@switch` dropping `iter()` context (`##`, `#@`, itext) from
   an enclosing `@dolist`.
 - Fixed `sandbox()` not restoring alias permissions on exit.
 - Added JIT/DBT source files to the Windows build (`engine.vcxproj`)
   and fixed POSIX portability issues (`mmap`/`mprotect` guards,
   `uint8_t` qualification) so the JIT headers compile cleanly on both
   platforms.
 - Removed dead `has_control_flow` helper from the SSA optimizer.

# Changes in 2.14.0.3 (2026-MAR-20):

 - Added `muxescape/` directory to distribution TOCs (configure failed
   without `muxescape/Makefile.in`).
 - Added `rv64/rv64blob.h` and `rv64/softlib.rv64` to distribution TOCs
   (build with `--enable-jit` failed without the RV64 blob header).

# Changes in 2.14.0.2 (2026-MAR-20):

 - Fixed incomplete distribution TOC files: many source files were
   missing from the unix and win32 distribution archives in 2.14.0.1.
 - Switched Windows build from /MT (static CRT) to /MD (dynamic CRT)
   and added `mux_fclose()` wrapper for cross-module FILE* handling.
 - Added `Startmux.bat` to the win32 distribution.
 - Added `softlib.rv64` to the win32 binary distribution.
 - Removed stale `buildnum.sh` from unix distribution.
