---
title: TinyMUX 2.13 CHANGES
date: January 1, 2027
author:
 - Brazil
---

# Changes in 2.13.0.19 (not released yet):

## Registers:

 - A command can have 100 named registers at a time. There was no limit,
   and every command in the queue has its own, so one player could use up
   the memory of the computer. The new setting is `max_named_qregs`.

## Signals:

 - The server no longer hangs forever when a signal comes at a bad moment,
   which can be at any `@restart`: the DNS helper ends then, and the
   server logged that while it was already writing to the log. All
   versions since 2.13.0.11 can do this. Signals now wait for a moment
   when it is safe, as in 2.14.

## Pueblo:

 - A text with very many changes of color could crash the server when it
   was sent to a player with the HTML and ANSI flags. Such a text is now
   cut when it gets too long, and its tags are closed.

## Crash:

 - Money was written to the database only at a dump, which is once an
   hour by default. A crash lost what had changed since, and a new player
   had none. Now it is written every 10 seconds.

## Damaged files:

 - `dbconvert` keeps what it can read from a damaged channel or mail
   file, says that the file is damaged, and exits with an error. A
   damaged channel file stopped it, and after a damaged mail file it
   exited as if all was well.
 - `dbconvert` checks that all the files it needs are there before it
   starts. A missing mail file was ignored.
 - `dbconvert` exits with an error when it cannot write the whole channel
   or mail file.
 - After a crash, a connection whose player is not in the database no
   longer stops the server from starting. The connection is closed.

## Full disk:

 - An attribute that was new while the disk was full was lost at the next
   start, also when it was set again after the disk had space. Now it
   cannot be made until its name can be saved.
 - Changes to objects, channels and mail that were made while the disk was
   full were lost at the next start: owners, powers, flags, parents,
   links, destroyed objects, new channels, new messages. Now the server
   tries to save them every 10 seconds, and before a `@dump`, a
   `@shutdown` and a `@restart`.
 - Wizards are told when the database cannot be written, and when it can
   be written again.

## Loading a database:

 - A flatfile with a text of more than about 16,000 characters no longer
   hangs `dbconvert` and the server. Such a file need not be damaged:
   2.14 and other servers allow longer texts. The text is cut to the
   7,999 characters that 2.13 allows.
 - A text that was cut while a flatfile was loaded is stored with its end
   marker, and not cut inside a character.
 - A damaged flatfile is refused, or loaded without the damaged part,
   instead of stopping the server or writing outside its memory. This
   covers object numbers (#806), attribute numbers (#808), and locks in
   the old format (#807).
 - A damaged database does not do so either. References to objects that
   cannot exist are removed when the game starts, and the log says how
   many (#810). Message numbers in the mail (#843) and the size of
   attribute values are checked.
 - An `input_database` name of nearly the maximum length no longer writes
   outside a buffer. (#1411)

## Network:

 - Host names are found again when several players connect at once. The
   helper took everything it read as one address, so the lookups were
   lost. One slow lookup no longer holds up the ones after it, and a
   name from outside is cleaned before it is shown. (#801, #1220, #1826,
   #1827)
 - The server stops with an error if it cannot open any of its ports,
   and no longer keeps running where nobody can connect. (#1803) On
   Windows, two servers could share one port.
 - `@email` sends the subject. It sent the name of the mail server
   instead.
 - A mail server that never ends its line no longer fills the memory, and
   one that does not answer is given up after two minutes. (#1802)
 - `@email` waits while another email is on its way, as in 2.12. It was
   refused, so a `@dolist` sent only the first one.
 - `@email` tries every address of the mail server, not just the first.
 - `@email` no longer waits two minutes and gives up when the mail server
   answers very quickly, as one on the same machine does.
 - Known problem: `@email` does not work on Windows in 2.13. It does in
   2.14.

## Telnet:

 - Clients can send up to 4,095 bytes in one telnet option instead of
   63. Longer lists of character sets, terminal types and environments
   were not used. What does not fit is ignored up to its end, and is
   never taken for something the player typed. (#1131)
 - The server answers a client that offers binary mode, and offers to
   suppress go-aheads. It looked at the state of the wrong side. (#1128)
 - An option that a client repeats is not answered again. (#1811)
 - The second of two environment variables is no longer skipped. (#1812)

## Functions:

 - A very large number means all of it, and no longer wraps around to a
   small one. `mid(abcdef,1,65538)` returned two characters, and
   `left(abcdef,4294967298)` as well. This covers `mid()`, `left()`,
   `right()`, `strtrunc()`, `delete()`, `extract()`, `elements()`,
   `wordpos()`, `repeat()`, `index()`, `ldelete()`, `replace()`,
   `insert()`, `round()`, `lrand()`, `space()`, `columns()`, `table()`,
   `wrap()`, `ljust()`, `rjust()` and `center()`. For a width that is too
   large, the last six return `#-1 OUT OF RANGE`. (#2329)
 - `lnum()` can count beyond 2,147,483,647.
 - `convtime()` reads fractions of a second with fewer than seven digits.
   `2023-01-01T00:00:00.5Z` was 0.005 seconds after midnight.
 - `sort()` and the like put `nan` first. One `nan` in the list left the
   other numbers unsorted.
 - Windows: `etimefmt()` is correct for more than 68 years.

## Converter:

 - Omega, the converter in `mux/convert`, is the one of 2.14. It keeps
   what it lost without a warning before:
     - From PennMUSH: every lock, the flags of an attribute that has more
       than one of them (such as `wizard mortal_dark`), and the times.
     - To PennMUSH: the default lock, and the parentheses in locks.
     - To RhostMUSH: the passwords. From RhostMUSH: the zones. A
       RhostMUSH game could not be imported at all.
   It finds out the type of a file, reads the flatfile of TinyMUSH 4,
   and converts 24-bit colors. `omega --list` shows the versions that
   it knows.
 - `-v latest` still writes version 4 for TinyMUX. 2.13 cannot load
   version 5, which is for 2.14: convert that with `-v 2.13`.

## Shutting down:

 - The server no longer uses memory it has released when its host name
   helper ends at the last moment of a shutdown. Nothing was lost, but
   the server could end with an error.

## Mail:

 - Renaming mail folder 1 no longer removes the name of folder 11.

## Logging:

 - Windows: `@log` lost its line when another program had the file open at
   that moment, for example a backup.

# Changes in 2.13.0.18 (2027-JAN-01):

This release fixes two security problems, and ends connections the way
2.12 did. Every game that runs 2.13 should upgrade, also from 2.13.0.17.

## Security fixes:

 - A player who did not read the output of the server could fill its
   memory. `output_limit` did not count what was already on its way to
   the client. That part is now limited as well, to 16 times
   `output_limit` or 1 MB, whichever is larger. After that, the oldest
   text is dropped first.
 - Anyone who could reach the port could make the server write a zero
   outside a buffer, without logging in, by typing an unknown command at
   the login screen. This could change the time at which somebody else
   had connected, so that `WHO` and `conn()` showed a huge number.
   (#2227)

## Connections:

 - When a connection ends, the commands that it sent and that have not
   run yet are dropped, as in 2.13.0.16 and before. 2.13.0.17 ran them,
   so somebody who flooded a game and hung up was not gone.
 - Players see the last text before the server closes their connection,
   such as `quit.txt` and the message of `@boot`. It was written after
   the connection was closed, and lost. On Windows, it can still be lost
   when earlier output is on its way to the client.
 - Players are told when a restart has finished.
 - `@boot/port` works for a connection at the login screen.
 - `LOGOUT` keeps the commands that the client sent after it, and what is
   known about the client, such as the size of its window. At the login
   screen, or from a forbidden site, `LOGOUT` closes the connection.
 - The reason for a disconnect is Netfailure when the client or the
   network ended the connection.

## Other fixes:

 - The server no longer hangs when it exits just after it starts, as with
   `netmux -v` or when the configuration file is missing.
 - A command removed by `@delcommand` is released the way it was
   allocated.

# Changes in 2.13.0.17 (2027-JAN-01):

This is a security release, and it also stops several ways of losing
data. Every game that runs 2.13 should upgrade.

Eddy Beaupré of the TinyMUSH project found the first two problems below,
reported them privately, and wrote the first fixes. Looking for more, we
compared 2.13 with the development version, and brought over what was
fixed there and still broken here.

## Security fixes:

 - A player without any privileges could stop the server on x86-64. A
   random-number function computed the size of its range in 32 bits, and
   the widest range overflowed to zero. The range is now computed in 64
   bits.
 - Windows: anyone who could reach the port could stop the server, without
   logging in, by closing connections while the server was sending to
   them. Memory was freed twice, or while the system was still using it.
   (#796, #1832)
 - The links to an object are now released when it is destroyed. Several
   tables outside the database keep the dbref of an object. When that
   object was destroyed and its dbref was used again, the new object
   took its place, and whoever owned the new object could supply softcode
   that runs with the privileges of the old one. This covers functions
   added with `@function`, commands added with `@addcommand`, `hook_obj`,
   the other configuration parameters that name an object (such as
   `thing_parent`, `player_parent` and `global_error_obj`), and channel
   objects.
 - Site bans hold. A narrow rule in `forbid_site` and the like replaced a
   wider one that begins at the same address (#799). No IPv4 rule matched
   a client that reached an IPv6 listener over IPv4 (#800), and no rule
   matched a connection that was kept across `@restart` (#1039, #1141).
   Hexadecimal numbers and numbers that are too large are now handled
   correctly in these rules.
 - A hook object set NO_EVAL let every command through its `permit` and
   `ignore` hooks. (#1280)
 - `step()` ran the attribute with the privileges of the caller instead of
   those of the object that owns it. `pose()` ran the SPEECHMOD of any
   player (#1107), and `objeval()` could read mail (#1106).
 - `@clone/cost` could open an exit in a room of somebody else (#855).
   `elock()` went on after it refused.
 - Hidden players no longer look connected in the flags shown for them
   (#1184), and names are escaped for Pueblo clients (#1186).
 - When a player was destroyed, their objects could go to whoever had
   taken the dbref of the one who gave the command. (#1183)
 - Nothing is sent in the clear on a TLS connection whose handshake is not
   complete. (#950)

## Fixes for lost data:

 - Channels keep their members and aliases. Each message on a channel
   deleted them from the database on disk, so they were gone after the
   next start. (#1191)
 - Channels and mail are loaded again at the next start in every game.
   Before, this only worked in a game that was converted with
   `dbconvert -C -m`. (#783)
 - When the creation of an object failed, for example because the disk was
   full, the server could delete every object in the database. (#1179)
 - `dbconvert -k` only checks a flatfile, but it replaced the database of
   the game with it. `dbconvert -u` did the same when it was given `-i`,
   as `db_unload` does.
 - `@dump/flatfile` keeps the previous file until the new one is complete,
   and reports errors. (#1869)
 - `@restart` is cancelled when `restart.db` cannot be written. The server
   used to go down and not come back. (#2041, #2043)
 - `dbconvert` no longer hangs on a flatfile that ends in the middle of
   the attribute list.
 - An error in a recurring task, such as the one that saves the database,
   no longer stops that task for good. (#2011)

## What an administrator should know:

 - Members and aliases of channels that were already lost cannot be
   recovered. Players whose aliases are gone have to join again, once.
 - If the log says that channels or mail of earlier sessions were never
   loaded, the server found rows that an earlier version wrote and never
   read. It keeps them in the tables `saved_channels`,
   `saved_channel_users`, `saved_player_channels`, `saved_mail_headers`,
   `saved_mail_bodies` and `saved_mail_aliases` of the database, and does
   not use them.
 - Look at your site rules before the upgrade. Rules that had no effect
   begin to work, and may refuse players whom you did not expect.
 - If a hook object is set NO_EVAL, test its `permit` and `ignore` hooks.
   They now decide.
 - `step()` runs its attribute as the object that has it, as `u()` does.
   Softcode that depended on the privileges of the caller must change.
 - The server does not start when it cannot read its configuration file.
   It used to start with an empty database under the default name.
   (#1601)
 - `db_load`, `db_unload` and `db_check` return the result of
   `dbconvert`, so a script can notice an error.
 - `@cdestroy` also removes the aliases for the channel.
 - `@dolist/now` runs its body as a list of commands, as `@dolist` does,
   and `@break` and `@assert` end the loop. A `;` in the body now
   separates commands.
 - `@destroy` now refuses any object that a configuration parameter
   names. It already refused four of them. Unset the parameter first, in
   the running game and in the configuration file.
 - Links that went stale before this upgrade: functions and commands
   added in the game are gone after a restart, and startup softcode adds
   them again. Channel objects are saved with the channels, so a stale
   one stays. Look at `@clist/full` after the upgrade, and correct any
   channel whose object is not the one you expect.
 - Windows: check that your server really has the version you expect. The
   Windows patch archives to 2.13.0.7 through 2.13.0.16 changed nothing:
   the lists that `apply_patch.bat` works from were empty, and it still
   reported success. If you updated with one of those, install the full
   package of 2.13.0.17.

## Crash and denial-of-service fixes:

 - `idiv()`, `remainder()` and `floordiv()` of the smallest integer by -1
   stopped the server on x86. (#805)
 - Nested brackets are limited by `function_recursion_limit`. They could
   use up the stack.
 - Other crashes: `tr()` with too few arguments, `lrooms()` with an exit
   linked to HOME (#1108), an attribute with many flags (#846),
   `@list cache` (#1382), `@cdestroy` of an unknown channel (#1189), an
   alias of a deleted command, `whisper` to an ambiguous name or to a
   quoted one (#858), a password that the system cannot check (#842), and
   a long USER value from a client (#1813).
 - A command that takes too long halts its own object, not the one that
   caused it. That could be #1. (#896, #1052)
 - SIGXFSZ no longer stops the server. (#1130)
 - Windows: an error at the wrong moment could stop the server from
   accepting connections. (#1830)
 - The stubslave no longer wedges the server. Lost bytes on its pipe
   could leave the whole server waiting for an answer that never came.
   (#2238) A damaged frame length is now refused instead of trusted.
   (#2244)
 - The stubslave exits when the server is gone, instead of using a full
   core until it is killed. (#2263)
 - The command quota is refilled correctly when the main loop wakes more
   often than once per timeslice. A connection that had used its quota
   could wait forever. (#2285)
 - Reading Unicode property tables stops at the first accepting state,
   instead of reading past the end of the table. On some compilers this
   gave wrong answers from `strlen()` for CJK text. (#2257)
 - The buffer for a password salt is one byte larger. MD5, SHA-256 and
   SHA-512 salts wrote one byte past its end. (#2277)
 - Telnet COPY lengths for UTF-8 are read as unsigned. (#2298)

## Connections and the queue:

 - On Linux, the server notices at once when a client closes its
   connection. (#737) A player whose connection could not be kept across a
   restart does not stay connected. (#1042)
 - A `@wait` that is refused does not count on the semaphore (#1051), and
   the fee for a refused command is returned (#1080).
 - Windows: TLS connections handle large output (#951) and several records
   in one packet (#1067). The number of connections is not limited to 57
   (#1069).
 - `max_players` also applies to `create`. (#1806)

## Other fixes:

 - Mail that arrives in the same second as the player is created is no
   longer hidden.
 - Wildcards and `wordpos()` work on characters instead of bytes, and
   wildcards ignore case in all alphabets.
 - `convtime()` accepts ISO dates such as `2000-01-01` again, and refuses
   a year that is out of range instead of changing it.
 - `rand()`, `die()`, `xor()`, `shl()`, `shr()`, `abs()`, `iabs()`,
   `max()` and `hasquota()` are correct with very large numbers. (#1109,
   #1255, #1402)
 - Arithmetic such as `mul(1.224744871391589,1)` does not change the last
   digit.
 - `accent(E,-)` is an E with a macron. (#816) `hastype()` does not add a 0
   to its error, and `timefmt()` refuses a time that is not a number.
 - `@clone/preserve` keeps the owner of a room or an exit (#1181), a page
   that is not delivered is free (#1187), `@poor` handles large numbers
   (#1402), and `@ps` shows the queue of an object with another owner
   (#857).
 - `@cboot`, `@cset/log`, `@flag/remove` and `@mail/fstats` report
   correctly.
 - Text that is cut to fit ends at a whole character. (#2232)
 - An object that was a player no longer inherits the credits or the
   queue limits of that player after `@toad` or `@destroy`, and neither
   does a new object with the same dbref. (#2279)
 - `terminfo()` with the name of a player works again. It always
   answered `#-1 NOT CONNECTED`. (#2236)
 - Flatfiles keep the flags and the owner of each attribute. Every
   flatfile written by 2.13.0.8 through 2.13.0.16 lost them. The game's
   own database was not affected, so write a new flatfile after the
   upgrade if you keep them as backups. If you restored a game from such
   a flatfile, set flags like `wizard` and `no_command` on its attributes
   again, and check its attribute locks.
 - Captures of regular expressions work again: `%0` to `%9` in commands
   and listens with the `regexp` flag, and the registers of `regmatch()`.
   They were always empty in 2.13.
 - `page/noeval` honors the switch when there is no `=`. (#2310)
 - `addcom` joins the channel again when the alias is left over from an
   earlier membership, and `@cboot` removes the alias. (#2295)
 - Current PennMUSH passwords (version 2, salted) are accepted after a
   conversion. (#2292)
 - `dbconvert -u` exits with an error when it could not write everything,
   so a backup script can notice. The flatfile is kept. (#2290)
 - Connect and idle times beyond 2^31 seconds are no longer truncated,
   and the time functions accept such values on Windows too. (#2229)
 - The server records what it wrote to the connect time of a connection,
   and logs when something else changed it. This is a diagnostic for a
   rare problem that is not solved yet. (#2227)
 - Sorting handles contractions that begin with an ASCII letter or have
   three code points, and keeps all 16 bits of an implicit weight.
   (#2302, #2305)
 - Three corrections to how text is divided into grapheme clusters:
   marks after a carriage return, pairs of regional indicators, and
   repeated zero-width joiners. (#2287)
 - A network handle of 0 is valid; it no longer means "no handle".
   (#2315)
 - The server and the stubslave build and run on macOS without changes
   to the Makefile. (#2255)
 - Windows: the patch is now a graft package, and `graft.exe` comes with
   it. It updates 2.13.0.15 or 2.13.0.16, completely or not at all, and
   leaves your configuration and database alone.
 - Windows: PCRE2 comes from vcpkg; see `vcpkg.json`. (#2212)
 - The Unicode License is included with the Unicode data. (#2307)

# Changes in 2.13.0.16 (2026-AUG-07):

Everything below the first three section headings (Crash and
denial-of-service, Networking, Other fixes) landed after the 2.13.0.15
release. Sections after that document the longer 2.13 cycle relative to
earlier 2.12-era material.

## Crash and denial-of-service fixes:

 - The evaluator's recursion limit is now reachable before the stack
   runs out. `mux_exec()` uppercased function names into an automatic
   `UTF8 TempFun[LBUF_SIZE]` — 8000 bytes, essentially its whole frame —
   and it recurses on both the `[` bracket path and the ufun body path,
   so each nesting level cost roughly 17 KB of stack. On a stock Linux
   server (8 MB stack) that put the physical ceiling at 490 levels,
   *below* the shipped `function_recursion_limit` default of 500: a
   player nesting `u()` about 491 deep crashed the server with SIGSEGV
   before `#-1 FUNCTION RECURSION LIMIT EXCEEDED` could fire. The buffer
   is now static, matching `mux_scratch` a few lines above it, dropping
   the frame from 8344 to 328 bytes and raising the ceiling to roughly
   8500. The default limit now has about 17x headroom. (#1990)
 - Windows: the EXE stack reserve is raised to 16 MB. `netmux.vcxproj`
   set none, so the build took the MSBuild default of 1 MB, and the
   recursion limit is calibrated against a Linux-sized stack. Measured
   on MSVC x64, stock 1 MB crashed at 58-60 levels and 8 MB still left
   the ceiling near 482 — below the configured 500 — so 8 MB was
   insufficient and 16 MB is used instead. The reserve is address space,
   not committed memory: private working set at boot is 4.2 MB versus
   4.6 MB stock, commit unchanged. (#1984)
 - `@lock` parser recursion is now depth-bounded. A deeply nested lock
   key (roughly 400 leading `!` characters) overflowed the stack and
   crashed the server. (#839)
 - `@mail` to a repeated mail alias no longer smashes the stack.
   `make_numlist()` collected recipients into a fixed 4000-entry
   automatic array with neither write bounded; alias expansion is not
   self-limiting the way direct recipients are, so a recipient list
   repeating one `*alias` — reachable by any non-guest player — could
   run past the end of it. Both writes now stop at capacity. No
   legitimate recipient list approaches 4000 entries.
 - Uncaught C++ exceptions on the network and task paths no longer take
   the process down. Barriers wrap connection event dispatch, `send_data`
   (drop the write and account `output_lost`), the task scheduler, and
   the accept branch of `run_main_loop` — the last of which sat outside
   the original try and could still reach `std::terminate`. (#2006)
 - `SIGABRT` now takes the same panic-restart arm as `SIGSEGV` and
   friends (fork, dump, re-exec) instead of logging and `exit(1)`, so an
   abort no longer costs more sessions than a null dereference on the
   same line. Uncaught exceptions that end in `abort()` therefore get a
   successor process as well. (#2006)
 - Panic restart under GANL works again. The signal path now records
   listener fds for `dump_restart_db()` (previously only graceful
   `@restart` did), and the core-dumping twin no longer runs full
   `exit()` destructors that tore down sockets the parent still needed.
   The panic path also runs a narrowed prepare that drops TLS without
   running a 100 ms event pump from a damaged address space. (#2027,
   #2028)
 - The legacy `getstring_noalloc()` read path is bounded. Its escaped
   branch capped each `fgets()` to the space remaining; the legacy
   branch did not, so three `\r`-continued lines walked the write
   pointer past the end of a static buffer and corrupted whatever
   followed it. This is not confined to old databases — the `*`
   EOF-marker read runs on every flatfile load — so a corrupt or crafted
   file could overflow on the ordinary load path.

## Networking (GANL) fixes:

 - Fix a connection teardown re-entrancy: the final `process_output()`
   is now gated on connection liveness. (#802)
 - Read events arriving on a connection that is already closing are
   ignored rather than processed. (#798)
 - `epoll`: a failed `epoll_wait()` is handled instead of spinning the
   main loop. (#791)
 - `epoll`: never fetch more events than the caller's array will
   accept. (#943)
 - `select`: `maxFd_` is clamped below `FD_SETSIZE` so the loop stays in
   bounds, and `FD_SET`/`FD_CLR` are guarded against descriptors at or
   above `FD_SETSIZE`. (#946)
 - `select`: a descriptor that is not found is no longer closed. (#947)
 - TLS: queued plaintext is no longer discarded when a write must be
   retried. (#948, #949)
 - TLS: ciphertext pending in the OpenSSL read BIO is capped, so a peer
   cannot grow it without bound. (#1282)
 - A dual-stack listener that silently binds IPv6-only now warns instead
   of appearing to have bound both families. (#739)
 - TLS descriptors are no longer carried across `@restart` or panic
   re-exec. An established TLS session was selected only while the
   handshake was in flight, and close was asynchronous — so
   `restart.db` could hand the successor a cleartext-adopted fd while
   the peer still framed TLS records. Selection and teardown are
   synchronous on both restart paths. (#2032)
 - Engine debug logging is off unless `GANL_DEBUG` is defined. Nothing
   in the build defined `NDEBUG`, so the old `#ifndef NDEBUG` gate was
   dead and every formatted `std::cerr` site (hundreds of flushes on the
   event path) was live in release tarballs. (#2089 / #2049)
 - Windows: the same `GANL_DEBUG` contract applies to IOCP, wselect,
   Schannel, and connection debug macros that had been hardcoded off
   (or unreachable) rather than controllable. (#2180)
 - Windows: `netmux.vcxproj` include and library paths are relative to
   the project file (`$(MSBuildProjectDirectory)` / `Pcre2Dir`) instead
   of hardcoded `C:\tinymux\...`, so a checkout outside that path builds,
   and a 2.13 tree cannot silently pull PCRE2 headers from another line
   still sitting at `C:\tinymux`. (#2185)

## Other fixes:

 - Reject an oversized CIDR prefix instead of silently truncating it. A
   sitelock prefix such as `/4294967296` did not fit in an `int` and
   truncated to 0, which passed the family range checks and produced a
   `0.0.0.0` mask matching every address — a mistyped prefix became a
   rule covering the entire address space. The value is now read as
   64-bit and range-checked before narrowing. Every prefix valid today
   parses identically.
 - Restore the `CResultsSet` field walk. An earlier C-style-cast sweep
   rewrote `p += sizeof(size_t) + n` as
   `p += sizeof static_cast<size_t>(+ n)` — a constant 8 — so
   `NextField` stepped over the length header but never
   the payload. Any result set with two or more columns returned
   pointers into the middle of field data, and a read could run past the
   end of the blob. Both walks are restored and each step is now
   bounded. Reachable through the `rsrec`/`rsnext` softcode functions;
   a game with no configured SQL slave cannot reach it.
 - Release the `EVP_MD_CTX` when a digest algorithm name is unknown,
   instead of leaking it.
 - `sqlslave`: const-correct the `reinterpret_cast`s so the module
   compiles with modern g++.

# Major changes that may affect performance and require softcode tweaks:

 - SQLite is now the always-on storage backend. All object metadata,
   attributes, comsys channels, and @mail are stored in a single SQLite
   database with write-through on every mutation. `@dump` performs a
   WAL checkpoint only — no flatfile serialization, no fork. Crash
   durability is immediate; no data is lost between dump cycles.
 - `@listen` `%0` now retains Unicode typographic (fancy) quotes.
   Pattern matching uses normalized ASCII quotes, but capture is from
   the original text. Applies to both `@listen` and `^-listen`.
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

# Feature Additions:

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
 - ALONE flag for rooms (#642).
 - TALKMODE flag for talk mode / dotty behaviour (#684).
 - `link_anywhere` power (#529).
 - `player_channels` config parameter to limit per-player channel
   membership (#517).
 - Support `#$` token substitution in `if()`/`ifelse()` (#560).
 - Optional delimiter argument to `channels()` (#678).
 - `@object/lockname` indirect lock syntax (#702).
 - Support `::` escape for literal `:` in `$-command` and `^-listen`
   patterns (#662).
 - Store full recipient list in sender's `@mail/bcc` copy.
 - Removed 99-member mail alias limit; `malias_t` now uses
   `std::vector<dbref>` instead of a fixed array.

# Bug Fixes:

 - Fix SIGSEGV/SIGABRT on login timeout — `shutdownsock()` bypassed
   GANL, leaving stale handle mappings that caused use-after-free when
   GANL detected the dead fd. All `shutdownsock()` calls in
   `netcommon.cpp` replaced with `ganl_close_connection()`.
 - Fix reverse DNS slave: strip trailing newline from input before
   calling `getaddrinfo()`. Latent since 2012 when `inet_addr()` was
   replaced; activated when GANL switched to stream pipes.
 - Fix whisper bugs: "to far" typo, `A_LASTWHISPER` not saved for
   quoted names with spaces, bare `w` with no arguments silently
   returning instead of reporting an error.
 - Fix `sqlite_sync_comsys` failing on orphaned channel aliases —
   skip player aliases pointing to deleted channels during import.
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
 - Fix Reality Levels for exits, @descformat, and lcon() (#644, #645,
   #646).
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
   ')' inside bounded mux_exec calls (affected parenmatch and nested
   function evaluation).
 - Fix trim_space_sep_LEN declaration/definition signature mismatch
   (const SEP& vs SEP*) that prevented cross-file linking.
 - Fix null handle crash in ModuleUnload when dlopen handle is NULL.
 - Fix NFC over-composition and DUCET contraction false-matches caused
   by pairs DFA generator not resolving undefined transitions before
   optimization. Regenerated NFC compose tables (129->1010 states)
   and DUCET contraction tables (27->294 states).
 - Fix collation NFC tiebreaker: normalize to NFC before binary
   comparison so canonically equivalent strings compare equal per UCA.
 - Restore timezone prefetch probes inadvertently disabled.
 - Fix a file-descriptor leak in the GANL `epoll` engine: the
   abnormal-disconnect path (a client RST or hangup) emitted a close
   event but never closed the socket or removed it from the engine, so
   every abrupt disconnect leaked one descriptor and a busy game
   accumulated thousands of orphaned sockets. Also close the accepted
   socket when connection setup fails to associate its context.
 - Fix a connect-time crash loop on a truncated or malformed
   `A_LOGINDATA`: `decrypt_logindata()` dereferenced a null field
   pointer, and `unset_signals()` spun forever on a missing loop
   increment, pinning the process at 100% CPU and defeating
   crash-driven `@restart` recovery. Field reads now fail safe and the
   signal-reset loop is fixed.
 - Fix `@restart` truncating the 64-bit connect/idle/start times
   through the 32-bit dbref channel in `restart.db` (Y2038), which
   corrupted the WHO "On For" column for any session spanning a
   restart. The times are now serialized as 64-bit and `restart.db` is
   bumped to version 5 (older versions still read).
 - Fix a rare `fork()` deadlock that could hang the server. The
   post-fork dump and stubslave children called `alarm_clock.clear()`,
   which locks a `std::mutex` held by the alarm thread; a child that
   forked during that brief window inherited the mutex locked with no
   owner and self-deadlocked before `exec`, and a later stubslave
   reboot then blocked the parent forever in `waitpid()`, parking the
   whole network loop. The children now reset the lock-free `alarmed`
   flag instead of taking the mutex, and the stubslave `waitpid()`
   calls are bounded (poll, then `SIGKILL`).

# Performance Enhancements:

 - Indexed @search via SQLite for owner, type, zone, parent, and flag
   queries.
 - Attribute cache preloading: built-in attributes (attrnum < 256) are
   bulk-loaded from SQLite on player connect and object move.
 - Disabled WAL auto-checkpoint for write-through operations;
   eliminates per-transaction fsync from the hot path. WAL is
   checkpointed at @dump and shutdown.
 - Combined CCC+NFCQC DFA: merged two separate DFA lookups into one,
   eliminating a full DFA traversal per non-ASCII codepoint in NFC
   quick-check and normalization.
 - Collation performance: Latin CE cache for U+0000..U+017F,
   ASCII byte-skip in FastLatinCmp, CJK inline implicit weights,
   bounded CE collection with overflow fallback, fast case-insensitive
   Latin sort keys, and buffered level comparisons.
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

 - Removed FiranMUX build.
 - Updated SAL annotations.
 - Fix ReSharper warnings and accept recommendations.
 - Updated to C++14 standard.
 - Updated to C++17 standard.
 - Replaced acache_htab, attr_name_htab, channel_htab, desc_htab, and
   descriptor_list with STL equivalent.
 - Replaced flags_htab, func_htab, and fwdlist_htab with STL equivalents
   (unordered_map).
 - Replaced 8 additional CHashTable instances with std::unordered_map.
 - Re-work the general case mux_string::tranform case to use STL map
   instead of scratch_htab.
 - Update ax_cxx_compile_stdcxx.m4.
 - Update configure.in and configure.
 - Concentrate #include files into externs.h.
 - Updated to autoconf v2.71 and improved build dependencies to prevent
   race conditions.
 - Applied const-correctness improvements to functions handling name
   formatting in the network user display.
 - Updated +help index in plushelp.txt to include +selfboot and mp.
 - Re-enabled timezone caching in timezone.cpp (a change in 2008 had
   inadvertently disabled caching, affecting timezone-related
   performance).
 - Improved safety of XOR operations in utf/strings.cpp by adding a
   helper function that validates input lengths and buffer sizes. This
   change does not affect the output.
 - Improved the emission of COPY and RUN phrases in utf/smutil.cpp to
   support multiple consecutive phrases when necessary. This change is
   developer-only and is a necessary precursor to handling certain data
   sets correctly; output remains unchanged.
 - Name conflicts and deprecated openssl interfaces forced a
   reorganization in SHA-1 and Digest.
 - Removed SAL annotations that were interfering with code clarity.
 - Refreshed muxcli.cpp and its header to modernize code style and clean
   up legacy constructs.
 - Updated the mux_alarm class to improve clarity and maintainability.
 - Removed the unnecessary deleter for mux_alarm on Unix, simplifying
   memory management.
 - Reordered operations to avoid a race condition, enhancing stability
   in concurrent scenarios.
 - Resolved a naming conflict involving bind() to prevent build
   ambiguities.
 - Refactored the time parser by replacing macro constants with
   C++-style constants for better type safety and clarity.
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
 - Replaced hand-rolled MT19937 with PCG (pcg64 with 128-bit state
   when available, pcg32 fallback). 32 bytes of state replaces 2496.
   Seeded from /dev/urandom with ASLR+time fallback.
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
 - Added 141 new smoke tests expanding coverage from 32 to 173
   functions (2.13.0.7).
 - Help entries for TALKMODE, citer(), player_channels, and
   talk_mode_default.
 - Document Master Room in COMMAND EVALUATION help topic.
 - Document multi-character separator support in squish() and trim()
   help.
 - Added help alias so 'help left()' displays strtrunc() topic.
 - Added prerequisites section and fixed step numbering in INSTALL.md.
 - SQLite 3.49.1 amalgamation bundled for both Unix and Windows builds.
 - SQLite schema versioning with automatic migration (currently v5).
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
 - Replaced IntArray with std::vector<int>.
 - Removed dead MEMORY_BASED, SQLITE_STORAGE, USE_GANL preprocessor
   conditionals.
 - Removed deprecated stack subsystem.
 - Removed dead cache statistics counters.
 - Removed database compression feature.
 - Remove SQLite calls from SIGUSR2, SIGSEGV, and crash signal
   handlers. Write-through makes them unnecessary and they risk WAL
   corruption.
 - Suppress verbose per-event GANL debug logging in production.
 - Updated help topics for Unicode-aware string functions (ord, chr,
   strlen, strmem, mid, citer, stripaccents).
 - Added 175 new smoke test cases expanding coverage to 348 total.
 - `dbconvert` supports `-C` and `-m` flags for comsys and mail
   flatfile import/export.
 - Reproducible builds: removed `MUX_BUILD_DATE`, `MUX_BUILD_NUM`,
   and `buildnum.sh`. Version strings use only `MUX_VERSION` and
   `MUX_RELEASE_DATE` from `_build.h`.
 - Documented mail helper attributes and admin mail attributes in
   help and wizhelp.
 - Updated table generator tools (classify, integers, strings, pairs)
   to support -o/-i flags for output file control.
