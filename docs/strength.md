# Strength

Matches with [fastchess](https://github.com/Disservin/fastchess), on the
i5-1135G7, with the balanced book `8moves_v3.pgn` (each opening played
with both colours); Elo with 95% confidence intervals, from the
pentanomial statistics.

| Match | Time control | Games | Result |
|---|---|---|---|
| Full speed against `--cycles 2000` (about 90 times slower) | 120+1.2 | 100 | +576 ± 192 Elo (94 wins, 1 loss, 5 draws) |
| Full speed against `--cycles 48000` (about 3.6 times slower) | 120+1.2 | 300 | +170 ± 35 Elo |
| Against micro-Max 4.8 (CCRL Blitz 1855) | 120+1 | 300 | −154 ± 38 Elo |
| Pondering against not pondering (book `UHO_4060_v4.epd`)\* | 30+0.3 | 100 | +70 ± 56 Elo |
| Pondering and not pondering, each against micro-Max 4.8\*\* | 30+0.3 | 400 | pondering −162 ± 50, not pondering −217 ± 48; difference +55 ± 57 Elo |

\* Not with fastchess, which does not support pondering, but through
python-chess, which sends `ponderhit` (or `stop` and the new position) as
lichess-bot does. 59% of the moves pondered on were played.

\*\* Also through python-chess. Both versions played the same 100
openings, each with both colours; the error of the difference is computed
from the differences per opening (the two versions' results correlate).
Against micro-Max, 48.5% of the moves pondered on were played.

- **On the CCRL Blitz scale**, v3.6.3 with its defaults rates **1782 ±
  23** (December 2026). Gauntlet against three engines from the CCRL
  Blitz list of 28 November 2026: 300 games against each, 900 in all,
  with `8moves_v3.pgn` (150 openings per opponent, each with both
  colours), five at a time on a Ryzen 5 PRO 230 (12 threads), with
  cutechess-cli 1.2.0. The time control is CCRL's 2'+1" scaled by
  Stockfish 10's `bench` (see the footnote below): 1,340 ms there, five
  at a time, against 2,054 ms on CCRL's i7-4770K, so 78.3+0.65.

  | Opponent | CCRL Blitz | Psion's score | Performance |
  |---|---|---|---|
  | TSCP 1.81 | 1610 | 68.0% | 1741 |
  | Rustic Alpha 3.0.0 | 1792 | 49.3% | 1787 |
  | micro-Max 4.8 | 1853 | 44.2% | 1812 |

  The rating is the maximum-likelihood fit with the three as fixed
  anchors (as Ordo computes it), the error a 95% interval from a
  bootstrap over the 450 opening pairs. It leaves out the anchors' own
  errors, ± 19 each on the CCRL list (computed with the other engines'
  ratings taken as exact, which understates them a little, by a few
  percent for engines with dozens of opponents): as Psion's rating comes
  out about equally from the three, independent errors add about
  ± 19/√3 = ± 11, so ± 26 in all (± 30 if they were fully correlated).
  Ordo 1.2.6 with the three as loose anchors (`-y`, standard deviation
  9.7, i.e. ± 19) and the draw rate taken from the games (`-D`) agrees:
  1782 ± 24.5, against ± 21.4 with fixed anchors (both treating the games
  as independent), while the anchors move by up to 8 Elo (TSCP up,
  micro-Max down). The performances (± 37 each, from the opening pairs)
  spread a little more than chance would give: χ² = 7.1 for 2 degrees of
  freedom (p ≈ 0.03), and 5.6 (p ≈ 0.06) with the anchors' errors. So
  the anchors fit together within their uncertainties, if barely. The
  result is about 80 Elo above the micro-Max match in the table above,
  played in October 2026 at 120+1 unscaled, before the tuned time
  management (v3.1), level *Infinite* (v3.4) and Psion's own time
  management (v3.6).

  micro-Max 4.8 (`umax4_8w.c`) and TSCP 1.81 were built from source and
  play through xboard; Rustic is the author's Linux binary from its CCRL
  package. micro-Max writes its promotions without the piece (`f7f8`),
  which WinBoard takes as a queen but cutechess rejects, so the build
  adds the `q`. Eight games did not end on the board:
  - micro-Max overran its clock four times without answering
    (cutechess: "connection stalls"). It checks the clock only between
    iterations, and in long endgames iterations answered from its hash
    table take no time, until a real deep one takes minutes (reproduced).
    Three times it was lost anyway; once (a bishop up, Stockfish −17
    for Psion) the game is counted as a loss for Psion (1783 with the
    recorded win).
  - Psion under-promoted to a knight three times, winning each time:
    micro-Max resigned ("I hate under-promotions"), and TSCP twice made
    an illegal move, as it reads the `n` of `c2c1n` as a queen (it
    expects `N`). The same happens under WinBoard at CCRL.
  - micro-Max once claimed Psion's `e7e8q` illegal; cutechess adjudicated
    the win for Psion (Stockfish +11.8).
- Psion gains about 90 Elo per doubling of the speed (1.83 doublings in
  the second match). So the engine is now some hundreds of Elo stronger
  than on the hardware of its time.
- Against micro-Max in the table above (October 2026, at 120+1 unscaled
  on the i5), Psion rated about 1700 on the CCRL Blitz scale. (Five
  of its 52 wins came from under-promotions to a knight, which micro-Max
  cannot represent: it resigns, also under WinBoard at CCRL. Without
  them the result would be about −167.) For comparison, the Swedish
  rating list (SSDF) has Psion on an 8 MHz Atari at 1791, a list once
  calibrated against human players; CCRL ratings are generally taken to
  be some hundreds of Elo below human ratings.
- Pondering gains about 55 to 70 Elo, about as much as 1.5 to 1.7 times
  the speed would (at 90 Elo per doubling); less against another engine,
  whose moves Psion predicts less often than its own. A move pondered on
  in vain costs about 0.05 seconds (the takebacks), which the time gained
  on the others more than makes up for.
- All these games in one rating list, computed with
  [Ordo](https://github.com/michiguel/Ordo) (errors are 95% intervals,
  relative to the anchor). The time controls are kept apart: Psion and
  micro-Max at 30+0.3 are other players than at 120+1. Both groups are
  anchored at micro-Max's CCRL Blitz rating of 1855, which CCRL measures
  at about 120+1, so for 30+0.3 this is only an approximation. Matches of
  identical engines are left out.

  | 120+1 (700 games) | Rating | Error |
  |---|---|---|
  | micro-Max 4.8 | 1855 | anchor |
  | Psion | 1699 | ± 38 |
  | Psion, 3.6 times slower | 1527 | ± 52 |
  | Psion, 90 times slower | 1117 | ± 163 |

  | 30+0.3 (500 games) | Rating | Error |
  |---|---|---|
  | micro-Max 4.8 | 1855 | anchor |
  | Psion, pondering | 1695 | ± 40 |
  | Psion | 1631 | ± 42 |

  In the second list the difference between pondering and not pondering
  is 64 ± 44 Elo (Ordo, from all 500 games, as independent games).
- For `UCI_Elo`, Psion at fixed speeds against two weaker engines on the
  CCRL Blitz list, TSCP 1.81 (then 1611) and Sargon 1978 1.01b (1167), at
  120+1 with `8moves_v3.pgn`, 300 games per match, four at a time. CCRL
  plays on an i7-4770K and scales the time control to each tester's
  machine by Stockfish 10's `bench`\*\*; here it gives about 2.1 million
  nodes per second (four at a time) against 1.92 million on the 4770K, so
  the opponents had about 1.1 times their CCRL time, worth some 8 Elo, and
  their ratings are raised by that much. Psion at a fixed speed does not
  depend on the host, as long as the host keeps up. Rated with Ordo,
  with TSCP, Sargon and micro-Max as loose anchors (± 21):

  | Psion | Opponent | Score | Rating | Error |
  |---|---|---|---|---|
  | 2,500 cycles | Sargon | 43.5% | 1122 | ± 51 |
  | 16,000 cycles | TSCP and Sargon | 20.0% and 79.0% | 1392 | ± 40 |
  | 100,000 cycles | TSCP | 43.3% | 1580 | ± 50 |
  | 187,000 cycles set, about 120,000 reached\* | TSCP | 52.7% (295 games) | 1646 | ± 50 |
  | `highest` (the micro-Max match above) | micro-Max | 29.2% | 1707 | ± 55 |

  A line through the first three gives Elo = 1597 + 86 × log2(cycles /
  100,000), which `UCI_Elo` uses; the other two fit it within their
  errors (`highest` is about 190,000 to 230,000 cycles here). The
  options are offered only with `--elo-options`, until the scale is
  calibrated again: Psion has become stronger since (level Infinite in
  v3.4), and the CCRL scale is not very realistic at this level anyway.

  \* With four games at a time the i5-1135G7 could not keep up with
  187,000 cycles in long searches: the search depth reached corresponds
  to about 120,000. It does keep up with 100,000.

  \*\* The reference: Stockfish 10's `bench` without arguments (16 MB
  hash, 1 thread, depth 13, the built-in positions) takes 2,054 ms for
  3,939,338 nodes on the i7-4770K. A time control is scaled by the bench
  time on one's own machine divided by 2,054 ms (40/15 becomes 40 in
  15 minutes times that factor), with the bench run under the same load
  as the games, e.g. four at a time. From CCRL's announcement "Modernising
  Our Lists Stage 2" (January 2020).
- Psion has no transposition table: during a search only about 4 KB of
  memory changes, in small areas such as move lists, and nothing that
  fills up as the search proceeds. Every search starts afresh, which
  costs it most in endgames. Compared with native engines it is also
  handicapped by the emulation: the emulated PC is much slower than a
  native program on the same machine.
