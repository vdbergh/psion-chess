# Implementation

`src/psion_mods/` holds everything that is not DOSBox:

| File | Contents |
|---|---|
| `psionmain.cpp` | `main()` and the headless video, mapper and joystick stubs. |
| `psion.cpp` | Starting Psion, keyboard input, reading the game state, the UCI controller. |
| `chess.cpp` | Logic that does not depend on the emulator (move derivation, UCI parsing, time allocation, syncing). Unit tested. |
| `psionfiles.cpp` | Checking Psion's files against their SHA-256 before they are run; unzipping. Unit tested. |
| `download.cpp` | `psion -d`: downloading and installing Psion's files. |
| `ocr.cpp` | Reading text and pieces from the screen. |
| `memscan.cpp` | A tool that locates Psion's board in memory (see [Other modes and tools](#other-modes-and-tools)). |

The adapter never modifies Psion or its memory. It gets its data in two
ways:

- **The game** (board, side to move, ply) is read from Psion's memory.
  Moves are derived from changes of the board, not from the screen: memory
  is exact and changes even when the screen is not redrawn.
- **Psion's analysis** (score and principal variation) is read from its
  memory too (below).
- **Everything else** is read from the screen: the level, the modes and
  prompts (2-player mode also from memory, which shows it sooner).

The rule: what must be exactly right to keep the game in sync comes from
memory; what is only checked, or shown to the user, may come from the
screen. The board on the screen proved unreliable for the game: the
cursor, highlighted squares and flashing kings cause misread squares,
and the screen shows neither the whole move list nor reliably whose
turn it is.

Psion is controlled only through simulated keypresses. The adapter checks
the effect of each key, in memory or on the screen, before it presses the
next one, and retries a few times if a key had no effect.

UCI is stateless: each `position` command gives the whole game. Psion,
on the other hand, keeps one game on its board, and the adapter is not
stateless internally: it compares the GUI's position with Psion's game
and changes the board incrementally whenever possible. Usually it only
enters the opponent's new move; otherwise it takes moves back (up to 100
plies) and enters the new ones. Only for another start position, a longer
takeback or `ucinewgame` does it start a new game (see [Controlling
Psion](#controlling-psion)). To the GUI this is invisible, apart from the
time it takes: a `go` without a new `position`, for example, first takes
back the move Psion has just played.

Psion keeps no node count. The adapter counts the nodes itself, by
counting the writes to the board Psion searches on (`nodes.cpp`, see
[search-internals.md](search-internals.md#node-count)). The depth is
that of the iteration that found the line, from Psion's iteration
counter c at `5A67` when it copied the line: (c + 1) / 2, so 2, 3, 4,
... up to 14 (see
[search-internals.md](search-internals.md#iterative-deepening-the-iteration-counter-5a67)).
That is the nominal depth h for the variant d = 1, but h − 1 for d = 3,
which searches h − 2 plies at full width and two more selectively,
and which costs about as much as a full-width search of h − 1 plies
would (between d = 1 at h − 2 and at h). Reported nominally, every
depth would come twice once the steps are 2 (d = 3 and then d = 1 at
the same h); this way the depth goes up by one with each such
iteration (by two with a step of 4, as before), and without a clock (only d = 3) the depths are even. A line is
shown again when a new iteration finds it (the d = 1 search often
confirms the line of the d = 3 one before it), but not when Psion shows
it again within the same iteration, as at the end of a search. The
selective depth is the deepest ply searched since `go`, from the
writes to Psion's ply counter at `7076`. The time (also for
`nps`) is measured by the adapter itself: from when Psion started to
think, so without entering the opponent's move. The last `info` line is
repeated before `bestmove` with the time and nodes of the whole search.
When Psion showed no line, as for a book move, the last line is `info
depth 1 time T nodes 1 pv` and the move. If Psion moves by itself during
`go infinite` or `go ponder` (a book move, a mate, a single legal move),
the last line comes at once, with the time and nodes up to then, and
only the `bestmove` waits for `stop` or `ponderhit`.

## Psion's memory

These offsets are relative to Psion's data segment. The adapter locates
it once, while Psion shows the start position: it tries DS first, and
otherwise scans memory for the start position. The segment is not
searched again later, because other board-like data in memory could be
taken for the game.

| Offset | Contents |
|---|---|
| `28AC` | The board: 64 bytes, a8..h8, a7..h7, ..., a1..h1. |
| `725B` | Side to move: `00` White, `FF` Black. Unreliable while the engine searches its own move. |
| `7260` | Ply counter (word). While pondering it includes the predicted reply. After set-up mode it starts at 20 (21 with Black to move). |
| `7262` | `80` in 2-player mode, `00` while Psion plays a side (from `c` on). It changes within about 10 ms of the key, while the screen follows 10 to 50 ms later. |

Square codes: empty `00`, pawn `2C`, knight `24`, bishop `1C`, rook `0A`,
queen `17`, king `01`; bit `80` is set for Black and bits `40`/`04` are
flags that do not change the piece. A promoted Black piece has other
codes until it moves, and while Psion's promotion prompt is up the
promotion square cycles through `08`, `10`, `18` and `20` (`+80` for
Black); the last of these can stay there until the board is redrawn. For
such a square the adapter takes the piece from Psion's search board at
`5B00` (0x88, words, the code in the low byte), which holds the position
after the move once Psion has played it: promoted pieces are queen `57`,
rook `0E`, bishop `1C`, knight `64` for White and `D3`, `8A`, `98`, `E0`
for Black (see [search-internals.md](search-internals.md#make-1c5c)).
Bit `04` (and
`40`) marks a king or rook that has moved. Psion's own record of that
(whether it may castle) is elsewhere, e.g. in its piece list (from `5BC0`
for White); a king or rook typed in set-up mode is marked as moved there,
while the board at `28AC` still shows it as unmoved.

The adapter reads these every 10 ms and derives each move from the change
of the board. It accepts a memory state once it has been unchanged for a
while: 20 ms if it differs from the last one by a single move (the usual
case, also for the position a takeback leads to, or with a piece looked up
on the search board, such as a promoted Black bishop), and 200 ms for any other
change, such as a new game, the position after set-up mode or a
resynchronization. The states Psion passes through while it plays a move,
such as a piece lifted, are not taken for positions. A single move is
accepted at once, though, when Psion has finished writing it: Psion
plays a move (its own or one typed) by first counting the ply at `7260`
and then copying its whole board to `28AC` twice, once with the piece
lifted and once with the move done. The node counter's write handler
sees whether such a copy is under way; a board that differs by one
move, read with the ply counter changed and no copy under way, is the
move done (see [search-internals.md](search-internals.md#playing-a-move)).
Castling, en passant and promotions still wait the 20 ms. While Psion searches
its own move, its board does not change, but its side-to-move byte is
unreliable: the adapter counts the plies itself instead. If no legal move
explains a change, it resynchronizes to the state in memory. Reads that
fail are ignored: Psion flashes the kings when it announces a draw or
mate.

## The screen

DOSBox renders each screen update into a 640x400 frame, which
`ProcessScreen` hands to `ocr.cpp`. `ocr()` turns it into 80x25 text by
matching each 8x8 cell against Psion's font, and `ocr_board()` reads the
pieces off the graphical board. Each row keeps its last non-blank
contents, because some rows blink. The adapter uses the text for:

| Row | Text | Used for |
|---|---|---|
| 6 | `PLAYER PLAYER` | 2-player mode is on (checked after each engine move, and before typing moves), when memory (`7262`) does not show it already. |
| 20 | `SET-UP POSITION`, `WHITE`/`BLACK` | Set-up mode, and the colour being set up. |
| 20 | `DRAW`, `CHECKMATE`, `STALEMATE` (instead of `YOUR MOVE`) | Psion considers the game over (only as long as the board is the one shown with the text, which stays a little after a takeback). |
| 22 | `LEVEL Infinite`, `LEVEL E` | The level is set (see below); easy mode (no pondering) is on. |
| 24 | `PROMOTE TO` | When to type the piece of a promotion. |
| 24 | `ILLEGAL MOVE`, `ILLEGAL POSITION` | A typed move was refused; the set-up failed. |

Row 20 also goes into the diagnostic message when Psion does not play a
move typed. Everything else (the game, the analysis, the depth, the
promoted pieces) comes from memory. The board read from the screen is
used only as the reference for `memscan`, and is read only then.

Reading the screen is the only way to get its text: Psion runs in CGA
mode 6 (640x200, two colours) and draws its text itself, as pixels,
without the BIOS. It is not a bottleneck. The OCR runs only when DOSBox
hands over a frame that has changed, and takes about 0.3 ms per frame.
DOSBox's drawing of the CGA screen into the frame is cheap too. During a
16-second search on an i5-1135G7, the drawing took 0.10 s and the OCR
0.016 s (56 frames), against 18.4 s of CPU time for the whole program:
about 0.6%. Nearly all the time goes to emulating the CPU.

## Controlling Psion

- Level: *Infinite*, so Psion moves only when told to (`m`, below), or
  by itself at a mate or a single legal move. Its iterations are then
  `03`, `07`, `0B`, ... (the variant d = 3 throughout; see
  [search-internals.md](search-internals.md#iterative-deepening-the-iteration-counter-5a67)).
  At that level, though, Psion never reads the keyboard again when
  the moves of the first two plies end in repetitions: every root move
  repeats a position, or is refuted by a first reply that does. It then
  searches nothing deeper and repeats its last iteration for ever (see
  [search-internals.md](search-internals.md#repetitions-in-the-search)).
  So when the adapter presses `m` it also writes `0B` (level 11) to the
  level byte `DS:725A`, at which Psion moves after its current
  iteration (within about 15 ms in those positions; otherwise it reads
  the `m` and moves at once), and it writes `0D` (*Infinite*) back
  before the next `c`. This works around a bug in Psion without
  changing its code; predicting such positions turned out to be
  unreliable. The level is set once, with `l`; the pause after each
  key ends as soon as the level shown changes. Up to v3.3
  the adapter used level 11 throughout, at which Psion's own time
  management can end a search after 90 s or more (see
  [search-internals.md](search-internals.md#psions-own-time-management-the-levels)),
  and its iterations are `05`, `09`, `0D`, ... (d = 1).
- `e` switches easy mode on: Psion does not think on the opponent's
  time. (Pondering, too, can hang in such positions.)
- Analysis mode (`a`) stays off. Each time the best root move changes,
  Psion copies the score and the first 8 moves of its principal variation
  to `DS:7150` for its analysis display, whether that is on or not (see
  [search-internals.md](search-internals.md), "The principal
  variation"). The node counter's write handler sees the copy completed
  and queues it, and each copy becomes an `info` line if its moves are
  legal on the board (castling rights are not checked). The score has 24
  units per pawn and is converted to centipawns (not rounded to tenths
  as on the display); 256 pawns or more is a mate. Its number of moves
  comes from the score too, which counts 2 per ply to the mate (see
  [search-internals.md](search-internals.md#mate-scores)), so also a
  mate beyond the 8 moves of the line is counted right. Moves are stored as from and to
  squares of the search board, without the piece promoted to: the first
  of queen, knight, rook and bishop with which the rest of the line is
  legal is assumed. If Psion then plays the promotion to another piece,
  a last `info` line repeats the line and its score with the piece
  played, if all of the line is still legal with it (later promotions
  are guessed again). The lines come at the start of each iteration (for
  the previous best move) and for each better move; the copy at the end
  of the search, a repeat, is not reported. Should Psion play a move
  other than that of the last line, a last `info` line gives that move
  alone, with the last score as a lower bound, e.g. `info depth 7
  seldepth 11 time 2950 score cp -10 lowerbound pv f3e5`. So does a promotion with which
  the line does not work. When the root fails low (no root move reached
  the window, a write of 0 to `713A`), the score of that iteration is at
  most the window's lower end, 20 units (83 cp) below the last score:
  an `info` line says so at once, with the depth of that iteration and
  the move of the last line alone (the move Psion would play until the
  search again shows a line), e.g. `info depth 6 seldepth 9 time 31
  score cp -1913 upperbound pv b7c6`. Such a fail low can take a long
  time to resolve: in one bot game the search again took 16 s to show
  its first line. When a root move fails high (it reached the window's
  upper end, a write of 0 to `704C`, which holds minus that end, with
  the ply counter still at the root), Psion shows nothing until its
  search again shows its line, but would now play it: an `info` line
  gives that move alone (the root move searched last) with the
  window's upper end, 20 units above the score of the iteration before,
  as a lower bound, e.g. `info depth 4 seldepth 9 time 57 score cp -54
  lowerbound pv f6e8` (WAC.001, after a line at -158 inside the window
  around -138). Should the search end before its line comes, the end
  of the search repeats that line, and Psion plays that move. Should the search end (by MOVE-NOW, or at Psion's own
  hard limit) while the move played is below the window of the
  iteration under way (its search in that iteration came back with no
  line, or the root failed low and the search again has shown nothing
  yet), a last `info` line gives that move alone with that upper bound
  and the depth of that iteration, e.g. `info depth 7 seldepth 9 time
  180 score cp -704 upperbound pv g8g7`.
- `2` sets 2-player mode, in which moves for both sides can be entered.
  After Psion's move the adapter presses `2` and waits until `7262`
  shows 2-player mode. The screen would not do: when Psion moves before
  the screen showed it thinking (as when `stop` comes just after `go
  ponder`), the screen may still show 2-player mode from before, so it
  cannot show that the key worked, and the adapter would wait 300 ms
  before taking back the moves after a ponder miss.
- `c` (Compute) starts a search, `m` (Move now) ends it when the time
  allocated to the move is used up.
- `t` takes back one ply, `$` starts a new game. Several plies are taken
  back with one `t` each, pressed at once; the position they lead to is
  accepted as soon as it is in memory. Up to 100 plies are taken back
  this way (in well under a second); beyond that, from another start
  position, or after `ucinewgame`, a new game is started and the moves
  are entered again, which takes about 0.35 s a ply.
- F3 enters and leaves set-up mode. For a FEN, the adapter starts a new
  game and enters set-up mode. Without castling rights it empties the
  board (`e`); with castling rights it keeps the start position, empties
  the squares that change (`0`) and types a rook again to remove its
  right. It moves the cursor to each square and types the piece, with `c`
  to change the colour, and leaves set-up mode with the side to move as
  the colour last set up. The kings come last, so that the board in
  memory is not taken for a position before it is complete. A new game
  first, for the start position, and because entered with Black to move,
  Psion leaves set-up mode with an invalid side to move. Psion treats a
  king or rook typed in set-up mode as moved, which is why those with
  castling rights are left where they stand; castling rights whose king
  or rook is not on its square are ignored. For an en passant square, the
  position before the pawn's double step is set up, and the step is then
  played.
- Pondering is done by the adapter, not with Psion's own pondering (see
  easy mode above): after `go ponder` the move to ponder on is entered and
  Psion searches as for `go infinite`; after `ponderhit` the time for the
  move counts from then on, while Psion goes on with its search. After
  `stop` (the opponent played another move) the adapter takes back that
  move and Psion's reply.
- After announcing a draw or mate, Psion stops accepting moves. In that
  case the adapter replies to `go` commands with `bestmove 0000`, preceded
  by an appropriate diagnostic message.
- Moves are entered by moving the cursor; F3 F3 (into and out of set-up
  mode) resets it to a known square.
- While Psion waits for the GUI, the emulation is stopped until the next
  command arrives, so an idle engine uses no CPU (unless it ponders).
  This starts once the effect of the last key has been seen (or 300 ms
  after it) and Psion has then been idle for 50 ms more, so that it has
  finished drawing the screen. Psion's own clock stands still meanwhile,
  which does not matter: the adapter keeps the time.

## Time management

By default, with a clock, Psion manages its time itself with its rules
from 1985: the adapter only computes the target T (below) and a hard
limit of 3T and writes them into Psion's memory (see
[proposal-own-search-steps.md](proposal-own-search-steps.md#implementation-psions-own-time-management)).
The adapter's own time management, described in this section from
"With a clock" on, applies with `--alt-tm`.

The basic time allocation per move (T below) is either given by the
`movetime` parameter of the `go` command or else by

    min(1/n * remaining_time + 3/4 * increment, 3/4 * remaining_time)

where `remaining_time` is given by the appropriate `wtime`/`btime`
parameter, `increment` by `winc`/`binc`, and `n` by the `movestogo`
parameter, if present. Otherwise `n` is 30 if the increment is non-zero
and 60 otherwise. (With `--tm-options`, `TM Moves`, `TM Moves Sudden
Death` and `TM Increment` change the 30, the 60 and the 3/4, for
tuning, and `TM Moves Slope` and `TM Moves Min` let `n` fall with the
move number, counted from the start position, down to a floor. `TM
Scale` multiplies the time for every move by a constant k: `remaining_time`
is then that of a virtual clock which has run at 1/k of the real one since
the first search of the game, so that every move gets k times what it
would get with the defaults, until the real clock runs low.) Without `movetime` or a clock there is no limit in
time if `go depth`, `go nodes` or `go mate` is given, and 5 seconds if
none is.

`go depth`, `go nodes` and `go mate` apply together with the time: the first limit
reached ends the search (not before `ponderhit`, nor with `go
infinite`), with MOVE-NOW as when the time is up, but without the
minimum below: the GUI asked for these limits, and Psion is searching
once they are reached. For the depth the node counter's write handler watches
Psion's iteration counter at `5A67` (see
[search-internals.md](search-internals.md#iterative-deepening-the-iteration-counter-5a67)):
once Psion has completed an iteration of at least the depth asked
(it starts the next one: the value before the last change of `5A67`),
Psion plays its best move. Without a clock Psion's depths are even, so
an odd depth is rounded up. Psion stops by itself after its iteration
at `1B` (depth 14). The nodes are compared with the node count
every tick (10 ms), so the search goes on a little longer: 20,145 nodes
for `go nodes 20000` and 200,179 for `go nodes 200000` on an i5-1135G7.
`go depth 2` after 1.a4 h5 stops after its first iteration, within
about 10 ms (with a 50 ms minimum, as the adapter once had, it went on
into the next iteration, and played the move that one preferred). `go mate n` is reached by a
line of this search that mates in at most n moves (with n < 0: that is
mated in at most -n moves; `go mate 0` counts as `go mate 1`). A depth or
node count of 0 or less counts as 1, so it is still a limit, not the
5 s fallback. Psion itself ends its
search when it has found a mate, also a longer one: `go mate 2` in a
position with a mate in 3 plays that mate (after 30 ms). Without a mate
the search goes on, like Stockfish's, until another limit, or until
Psion stops after its iteration at depth 14.

There are several complications, however, that have to be dealt with:

- Many GUIs send `position` and `go` together, a few microseconds apart.
  So entering the opponent's move (about 20 ms) has barely begun when
  `go` arrives. This is even worse if a new position has to be set up
  via `position fen`. This "setup time", i.e. the time still needed to
  set up the position *after the `go` command is received*, is counted
  from `go` as well, so it comes out of the allocated time. For GUIs or
  match runners (such as fastchess) that send `isready` after the
  `position` command, this setup time is of course zero.
- But the adapter ensures that at most 30 ms of the setup time comes
  out of the allocated time. Entering the opponent's move takes 20 ms
  (castling or en passant 40 ms, a promotion 50 to 60 ms, a capture now
  and then 30 ms). Setting up a new position from scratch, from a FEN or
  by replaying the moves (e.g. after `ucinewgame`), takes much longer
  (0.6 to 0.9 s for a FEN on an i5-1135G7) and would otherwise leave
  Psion hardly any time to think.
- The adapter makes sure that Psion completes its first iteration
  (depth 3, or 2 without a clock), for otherwise Psion plays very weak moves. It does so once
  Psion starts its next iteration (or plays a move itself), on average
  4.5 ms after it started to think (at most 17 ms in 200 positions from
  games), or after 50 ms at the latest, should that iteration take
  longer.
- Once Psion is told to move, it takes some time to play the move and
  for the adapter to report it (about 10 ms on an i5-1135G7), and then
  the move still has to reach the opponent via the GUI or the network.
  This time is estimated by the `Move Overhead` option, and has to be
  subtracted from the allocated time as well.

The result is that after receiving `go`, Psion is told to move at

    setup_time + max(allocated_time - min(setup_time, 30 ms)
                     - move_overhead, 0)

but not before Psion has completed its first iteration, which takes it a time d
(about 5 ms, but the adapter looks every tick of 10 ms). For a setup
time of at most 30 ms, the usual case and the one assumed from here on,
this can also be written more compactly as

    max(allocated_time - move_overhead, setup_time + d)

The actual time a move takes is then

    max(allocated_time - move_overhead, setup_time + d) + real_overhead

where `real_overhead` is the time the move really takes from then on.
Assuming that `move_overhead` and `real_overhead` coincide, this
simplifies to

    max(allocated_time, setup_time + move_overhead + d)

With the default `move_overhead` of 10 ms, a setup time of 20 ms (to
enter the opponent's move) and d rounded up to the tick, this becomes

    max(allocated_time, 40 ms)

On the other hand, for a GUI that sends `isready` first, the setup time
is zero, so that we get

    max(allocated_time, 20 ms)

The following table summarizes this: the time a move takes by the
formulas, and in parentheses the median measured on an i5-1135G7 (25
positions from the UHO openings each, after a move that is not castling,
en passant or a promotion).

| | With `isready` | Without |
|---|---|---|
| `go movetime 0` | 20 ms (20) | 40 ms (40) |
| `go movetime 20` | 20 ms (20) | 40 ms (40) |
| `go movetime 50` | 50 ms (50) | 50 ms (50) |
| `go movetime 100` | 100 ms (100) | 100 ms (101) |
| `go movetime 150` | 150 ms (151) | 150 ms (151) |

Note that Psion can also move earlier: from its book, or when it finds
the move at once (a mate).

The case of `ponderhit` is similar, with the time counted from
`ponderhit` instead of `go`, except that Psion has been thinking all
along: the setup time is zero and the minimum plays no part
(unless `ponderhit` comes before the move pondered on has even been
entered).

### With a clock

With a clock (`wtime`/`btime`, after `go` or after `ponderhit`), the
adapter does not simply move at T but follows Psion's search. Not with
`go movetime` (the GUI asked for that time), nor with `go infinite` or
only `depth`, `nodes` or `mate`; while pondering nothing changes. It
uses two times, counted from `go` (or `ponderhit`), and both treated
like `allocated_time` above (the setup time, `Move Overhead`, the
first iteration as a minimum):

- the **target** S = T;
- the **maximum** H = min(2 · T, 75% of the remaining time), which is
  never exceeded.

The adapter presses MOVE-NOW at the first of these moments:

1. **Soft stop.** A new iteration starts after 40% of S. An iteration
   costs about 15 times the previous one, so one that starts this late
   rarely finishes even its first move, and hardly ever changes the
   move. After `ponderhit` this only applies to iterations that start
   after it.
2. **Target.** The elapsed time reaches S, unless the iteration is
   unsettled. It then goes on until the condition no longer holds, H is
   reached, or a new iteration starts:
   - it has searched its first root move (the previous best, searched
     again), but fewer than 4 root moves. The new best move comes
     mostly among the first four or five, which cost little after the
     first. If the first move is not done at the target, the search
     stops: finishing it would mostly confirm the move Psion already
     plays;
   - no root move has come back inside Psion's window yet: the previous
     best has come back below it with no other move above it so far,
     or all moves have, and Psion is searching them again with
     alpha = −∞ (a fail low) and has no line yet. The move Psion would
     play is then one just refuted, of unknown score. A fail low open
     at the target counts as a first move done;
   - the iteration has failed low: after a fail low Psion's move
     ordering is probably broken, and the position more uncertain than
     Psion thought. It goes on until H.

   After a fail low all root moves are searched again, so the count of
   root moves starts again at the fail low.
3. **Maximum.** The elapsed time reaches H. While no root move is
   inside the window, and in an iteration that has failed low, H is
   min(4 · T, 75% of the remaining time) instead: the search after a
   fail low then nearly always finishes, and the move played comes from
   it rather than from a search cut off by the clock.

Each rule was kept because a match showed a gain, except the larger
maximum, kept because it cost nothing: in self-play at 10+0.1, the soft
stop gained about 28 Elo, the minimum root moves about 50 more, going
on after a fail low about 12 more. Against the old time management
directly, the defaults gained 69 ± 12 Elo at 10+0.1 and 51 ± 13 at
30+0.3, with about 3% less time per move. The measurements, the matches and the
rules that were tried and dropped are in
[time-management.md](time-management.md). They were played with the
`TM ...` UCI options, which `--tm-options` offers; their defaults are
the values above.

The time used per move stays about the same as with T alone: the soft
stop saves about as much as the other rules spend. At 75% of the
remaining time, the margin at H is a quarter of the remaining time plus
`Move Overhead`. The `Clock Buffer` option (R ms, default 100) caps H,
and T, at the remaining time less R as well: when the clock runs low
with an increment i, it settles where the cap is i, at 4/3 i without
the buffer (a margin of i/3) and at i + R with it (a margin of R), if
that is more. At 10+0.1, in 1000 game pairs with `TM Scale` 110, the
buffer of 100 ms kept the clock at 169 ms or more, while without it
the clock went down to 100 ms and 15 games were lost on time with
overruns of 1 to 51 ms (none with the buffer), at no measurable cost
(+5.0 ± 11.2 Elo for the buffer).
Increase `Move Overhead` on a loaded machine or over a network.

Psion usually plays its move within 20 ms of MOVE-NOW, but a move that
ends the game (a mate, or a draw by repetition or the fifty-move rule)
sometimes takes it 150 to 300 ms: in the 10+0.1 matches 4 of about 120
such moves, which lost on time with the clock near 200 ms. So if Psion
has not moved 50 ms after MOVE-NOW and the best move of its last line
ends the game by the rules, the adapter sends that move as `bestmove`
at once ("Reporting e1e2, which ends the game, before Psion plays it"
with `--verbose`). The game is over then, so it does not matter if
Psion plays another move, and the commands that follow wait until it
has moved. The adapter counts the fifty moves from the position given,
and a position with an en passant square differs from the same one
without, so it may miss such a draw, but never sees one that is not.

With `--verbose` the adapter logs why it pressed MOVE-NOW: "Time up
after N ms: target E%" (with ", drop" when extended by the
`TM Drop Extension` of `--tm-options`), or "iteration NN started after
N ms" for the soft stop. When it goes on at the target, it logs "Target
after N ms with K root moves searched" (with ", no line" when no move
is inside the window yet, ", fail low" when the fail low is open, and
", failed low" after a fail low), and at the end ", min moves done" (or
", min moves cut" if H came first).

What the adapter reads of Psion's search comes from the write handlers
in `nodes.cpp`:

- the start of an iteration: a change of `5A67` (also used for
  `depth`), seen at the next tick (10 ms);
- the first move's score in an iteration: the first PV copy at `7150`
  in that iteration, compared with the last one before it
  (`Nodes_FirstLineDrop()`; not when either is a mate score);
- a fail low: a write of 0 to `713A`, open until the next PV copy
  (`Nodes_FailLowOpen()`; `Nodes_FailLowSeen()` for the rest of the
  iteration). In the probe matches `713A` was set to 0 only by fail
  lows, from iteration `05` on. After a line it is queued with the
  lines (`Nodes_TakePv()`), with the window's lower end;
- a fail high: a write of 0 to `704C` after a nonzero one in the same
  iteration (minus the window's upper end, written at the start of each
  iteration), queued with the lines after a line, with that end and
  the root move searched last; open until the next PV copy (a move
  below the window then no longer counts for `Nodes_BelowWindow()`);
- the root moves searched in the current iteration: the ply counter
  `7076` going from ply 1 (the root) to ply 2 makes a root move, which
  `5A6E` then holds; each is counted once per iteration
  (`Nodes_RootMovesDone()`, not counting the move being searched; the
  first counts as searched once its line has come, even before the
  next move is made), and again from a fail low;
- whether a root move has come back inside the window: a line in the
  current iteration, or since the last fail low (`Nodes_HaveLine()`).

## Quirks

How the engine handles what the UCI protocol leaves open or forbids:

- Values out of range in `go` are clamped rather than rejected. A
  negative clock (`wtime`, `btime`) or `movetime` counts as 0: the time
  used up, so Psion moves after its first iteration. Negative
  increments count as 0, and a `movestogo` of 0 or less as not given.
  A `depth` or `nodes` of 0 or less counts as 1, so it is still a limit
  (`go depth -3` searches Psion's first iteration, depth 2). `go mate n`
  keeps its sign: a negative n means being mated in at most -n moves,
  and `go mate 0` counts as `go mate 1`. Values beyond ±2147483647 count
  as ±2147483647, and a missing or non-numeric value as 0 (for `depth`,
  `nodes` and `mate`, then, as the smallest limit).
- `go` without a new `position` searches the same position again, also
  after a search: the move Psion has just played is taken back first.
  Before any `position`, and after `ucinewgame`, that is the start
  position.
- `position`, `go` and `ucinewgame` that arrive during a search, or while
  a `go` is still setting up its position, wait until that search has
  sent its `bestmove`; so do the commands after them, to keep their order.
  Polyglot, for example, sends `position` and `go` right after `stop`
  after a ponder miss, without waiting for the `bestmove`.
- `stop` and `ponderhit` apply to the current search at once, also when
  other commands wait, unless a `go` waits: then they apply to the
  search of that `go`. `quit` always takes effect at once, and `isready`
  during a search is answered at once (unless commands wait before it).
- `go` during a search, before its `bestmove` or a `stop`, is against
  the protocol and ignored, with an `info string`: waiting, it would
  take the `stop` meant for the running search, which would then not
  end (a `go infinite` never). The same for a second `go` after `stop`.
- `stop` before the search has started (the position is still being set
  up): after `go ponder` the answer is `bestmove 0000` at once; otherwise
  Psion searches briefly once it can.
- `go` in a position Psion considers over (mate, stalemate, or a draw by
  repetition or the fifty-move rule) is answered at once with
  `bestmove 0000`, after `info string Game over (Psion shows DRAW)` (or
  `CHECKMATE`, `STALEMATE`). A mate or stalemate is seen from the
  position itself, without waiting for Psion to show it (`info string
  Game over (checkmate)`, or `stalemate`); on a slow machine Psion may
  still be drawing the text when `go` comes. If Psion shows a draw only
  after the search was started, it ignores the `c`, and the result it
  shows answers the `go` within about 300 ms (`c` and `m` do not count
  as keys that change the board). After `go infinite` or `go ponder` the
  answer comes with `stop` or `ponderhit`, as for any move found early
  (whose last `info` line comes at once).
- A position with an illegal move is reported at once with `info string
  Illegal move a2a4` (with `(checkmate)` or `(stalemate)` if the game
  was already over before it), one that cannot be set up with `info
  string Invalid FEN`, `info string Psion does not accept e1g1` or `info
  string Cannot set up the position`. Psion ends a game at a threefold
  repetition (or by the fifty-move rule) and then takes no more moves:
  moves after that are reported as soon as Psion shows the result, e.g.
  `info string Psion does not accept g1f3: game over (Psion shows
  DRAW)`. A `go` in such a position is answered with `bestmove 0000`.
  Psion's repetition test ignores castling and en passant rights, so it
  can also end a game the rules do not, e.g. after a rook moves away and
  back, losing the right to castle (see
  [search-internals.md](search-internals.md#repetitions-in-the-search)).

## Other modes and tools

Environment variables for experiments:

| Variable | Effect |
|---|---|
| `PSION_TWOPLAYER` | Stay in 2-player mode: moves for both sides from stdin. |
| `PSION_MEMSCAN` | Locate the board in memory by correlating memory snapshots with the board on screen. |
| `PSION_MEMDUMP` | Directory to write memory snapshots to (with `PSION_MEMSCAN`). |

`tools/find_state.py` searches such snapshots for side-to-move flags and
counters; `tools/match.py` plays two engines against each other;
`tools/lichess_check.py` checks the engine with python-chess, the way
lichess-bot uses it. `tools/uci_log.py` runs the engine with `--verbose`
in a match and logs its UCI traffic and diagnostics, one file per engine
instance. `tools/position_test.py` tests a time management idea on
positions: the engine moves at several times and Stockfish judges the
moves (see the last section of [time-management.md](time-management.md)).
`tools/lichess_position.py` prints the `position startpos moves ...`
command for the position in a Lichess link, since Psion searches a
position set up from a FEN differently from the same position reached by
the moves (see [Limitations](../README.md#limitations)).
`tools/psion_book.py` dumps Psion's opening book from `Chess2.ovl` (see
[opening-book.md](opening-book.md)).
`tools/lichess-bot-update.sh`, run daily by the workflow
`lichess-bot-update.yml`, opens an issue when upstream lichess-bot is
newer than the version the Lichess bot runs (`deploy/lichess-bot.txt`).
