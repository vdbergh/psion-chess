#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#ifndef _WIN32
#include <sys/time.h>
#endif
#include <time.h>
#include <queue>
#include <vector>
#include <algorithm>

#include "shell.h"
#include "keyboard.h"
#include "timer.h"
#include "psion.h"
#include "ocr.h"
#include "memscan.h"
#include "nodes.h"
#include "chess.h"
#include "psionfiles.h"
#include "mem.h"
#include "regs.h"
#include "cpu.h"

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <fcntl.h>
#include <io.h>
#endif

unsigned int GetTicks() {
    static bool firsttime = true;
#ifndef _WIN32
    // A monotonic clock: the wall clock can be stepped (by NTP, say),
    // and a step back made the elapsed times negative.
    double static msec_first;
    double msec;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    msec = ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
    if (firsttime) {
        msec_first = msec;
        firsttime = false;
    }
    return (unsigned int)(msec - msec_first);
#else
    // GetTickCount() is too coarse (10-16 ms) for the timing here.
    static LARGE_INTEGER frequency, first;
    LARGE_INTEGER now;
    if (firsttime) {
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&first);
        firsttime = false;
    }
    QueryPerformanceCounter(&now);
    return (unsigned int)((now.QuadPart - first.QuadPart) * 1000 /
                          frequency.QuadPart);
#endif
}

void Delay(int msec) {
#ifndef _WIN32
    struct timespec tm;
    tm.tv_sec = msec / 1000;
    tm.tv_nsec = 1000000 * (msec % 1000);
    nanosleep(&tm, NULL);
#else
    Sleep(msec);
#endif
}

namespace psion {

    static bool uci_mode = false;
    static bool verbose = false;

    void SetVerbose(bool on) {
        verbose = on;
    }

    bool Verbose() {
        return verbose;
    }

    // Whether the "TM ..." options are listed and accepted (--tm-options).
    static bool time_options = false;

    void SetTimeOptions(bool on) {
        time_options = on;
    }

    // Whether UCI_LimitStrength and UCI_Elo are listed and accepted
    // (--elo-options): their scale needs to be calibrated again.
    static bool elo_options = false;

    void SetEloOptions(bool on) {
        elo_options = on;
    }

    // Psion's own time management with a clock (the default, not with
    // --alt-tm; see docs/proposal-own-search-steps.md): the adapter gives
    // Psion a target and a hard limit, and Psion decides by itself when to
    // start an iteration and when to move, with MOVE-NOW only as a
    // fallback. Its clock then runs this many times faster than the wall
    // clock (--clock-factor), less for long searches.
    static bool authentic_tm = false;
    static double authentic_clock_factor = 1;

    void SetAuthenticTm(double clock_factor) {
        authentic_tm = true;
        authentic_clock_factor = clock_factor;
        TIMER_SetClockFactor(clock_factor);
    }

    // Writes complete lines only, each with a single write, so that a GUI
    // that merges stderr with stdout never splits a line of either.
    void WriteLines(FILE *out, std::string &pending, const char *text) {
        pending += text;
        size_t end = pending.rfind('\n');
        if (end == std::string::npos) {
            return;
        }
        fwrite(pending.data(), 1, end + 1, out);
        fflush(out);
        pending.erase(0, end + 1);
    }

    // Diagnostics, only with --verbose (or "debug on"). They go to stdout
    // in the interactive modes; in UCI mode, where stdout is reserved for
    // the protocol, to stderr.
    static void say(const char *format, ...) {
        static std::string pending;
        if (!verbose) {
            return;
        }
        char buf[4096];
        va_list args;
        va_start(args, format);
        vsnprintf(buf, sizeof(buf), format, args);
        va_end(args);
        WriteLines(uci_mode ? stderr : stdout, pending, buf);
    }

    class GameState {
      public:
        StartPosition start;            // the position the game started from
        int base_ply;                   // Psion's ply counter there
        std::vector<std::string> moves; // from start
        bool thinking;
        GameState();
    };

    GameState::GameState() {
        start = StandardStart();
        base_ply = 0;
        thinking = false;
    }

    GameState game_state;

    // Keys for Psion. A key (with its modifier, if any) is passed on once
    // Psion has taken the previous one from the BIOS keyboard buffer, so
    // keys go in as fast as Psion reads them and the buffer never fills.
    class KeyBoardBuffer {
        struct KeyEvent {
            KBD_KEYS key;
            bool pressed;
        };
        std::queue<std::vector<KeyEvent> > strokes;
        bool waiting;       // for Psion to take the last key
        bool arrived;       // the last key is in the BIOS buffer
        unsigned int tail;  // BIOS buffer tail when it was sent
        unsigned int since; // when it was sent
        void Push(std::vector<KeyEvent> &stroke, KBD_KEYS k, bool pressed);

      public:
        KeyBoardBuffer();
        void SendKey(KBD_KEYS k);
        void SendKey(KBD_KEYS modifier, KBD_KEYS k);
        void ProcessKeys();
        bool Empty();
    };

    // The BIOS keyboard buffer: head and tail offsets in segment 0040.
    const unsigned int BIOS_KBD_HEAD = 0x41A;
    const unsigned int BIOS_KBD_TAIL = 0x41C;
    // A key that has not reached the BIOS buffer by then (e.g. a key
    // without a character) is taken to be handled.
    const unsigned int KEY_ARRIVAL_MS = 50;

    KeyBoardBuffer::KeyBoardBuffer() {
        waiting = false;
        arrived = false;
        tail = 0;
        since = 0;
    }
    void KeyBoardBuffer::Push(std::vector<KeyEvent> &stroke, KBD_KEYS k,
                              bool pressed) {
        KeyEvent e;
        e.key = k;
        e.pressed = pressed;
        stroke.push_back(e);
    }
    void KeyBoardBuffer::SendKey(KBD_KEYS k) {
        std::vector<KeyEvent> stroke;
        Push(stroke, k, true);
        Push(stroke, k, false);
        strokes.push(stroke);
    }
    // Key combination such as shift-4 ('$') or ctrl-L.
    void KeyBoardBuffer::SendKey(KBD_KEYS modifier, KBD_KEYS k) {
        std::vector<KeyEvent> stroke;
        Push(stroke, modifier, true);
        Push(stroke, k, true);
        Push(stroke, k, false);
        Push(stroke, modifier, false);
        strokes.push(stroke);
    }
    // True once all keys have been taken by Psion.
    bool KeyBoardBuffer::Empty() {
        return strokes.empty() && !waiting;
    }
    void KeyBoardBuffer::ProcessKeys() {
        unsigned int head = mem_readw(BIOS_KBD_HEAD);
        unsigned int now_tail = mem_readw(BIOS_KBD_TAIL);
        if (waiting) {
            if (!arrived) {
                if (now_tail != tail) {
                    arrived = true;
                } else if (GetTicks() - since >= KEY_ARRIVAL_MS) {
                    waiting = false;
                }
            }
            if (arrived && head == now_tail) {
                waiting = false;
            }
            if (waiting) {
                return;
            }
        }
        if (strokes.empty()) {
            return;
        }
        const std::vector<KeyEvent> &stroke = strokes.front();
        for (size_t i = 0; i < stroke.size(); i++) {
            KEYBOARD_AddKey(stroke[i].key, stroke[i].pressed);
        }
        strokes.pop();
        waiting = true;
        arrived = false;
        tail = now_tail;
        since = GetTicks();
    }

    KeyBoardBuffer keyboard_buffer;

    void ResetCursor() {
        keyboard_buffer.SendKey(KBD_f3);
        keyboard_buffer.SendKey(KBD_f3);
    }

    void SendMove(bool white, int file1, int row1, int file2, int row2) {
        int i;
        int file0, row0;
        ResetCursor();
        file0 = 0;
        if (white) {
            row0 = 1;
        } else {
            row0 = 6;
        }
        for (i = file0; i < file1; i++) {
            keyboard_buffer.SendKey(KBD_right);
        }
        if (row1 >= row0) {
            for (i = row0; i < row1; i++) {
                keyboard_buffer.SendKey(KBD_up);
            }
        } else {
            for (i = row0; i > row1; i--) {
                keyboard_buffer.SendKey(KBD_down);
            }
        }
        keyboard_buffer.SendKey(KBD_enter);
        if (file1 <= file2) {
            for (i = file1; i < file2; i++) {
                keyboard_buffer.SendKey(KBD_right);
            }
        } else {
            for (i = file1; i > file2; i--) {
                keyboard_buffer.SendKey(KBD_left);
            }
        }
        if (row1 <= row2) {
            for (i = row1; i < row2; i++) {
                keyboard_buffer.SendKey(KBD_up);
            }
        } else {
            for (i = row1; i > row2; i--) {
                keyboard_buffer.SendKey(KBD_down);
            }
        }
        keyboard_buffer.SendKey(KBD_enter);
    }

    // Whether dir contains Chess.exe (in any case on Linux).
    static bool has_psion_files(const std::string &dir) {
        static const char *names[] = {"Chess.exe", "CHESS.EXE", "chess.exe"};
        size_t i;
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            FILE *f = fopen((dir + "/" + names[i]).c_str(), "rb");
            if (f) {
                fclose(f);
                return true;
            }
        }
        return false;
    }

    // Emulated cycles: the budgets of the emulated milliseconds begun, less
    // what is left of the current one. (Cycles skipped by HLT count too,
    // but Psion does not halt while it searches.)
    static double cycles_begun = 0;

    static void count_cycles() {
        cycles_begun += CPU_CycleMax;
    }

    static double emulated_cycles() {
        return cycles_begun - CPU_CycleLeft - CPU_Cycles;
    }

    bool Psion_Init(DOS_Shell *d) {
        char input_line[CMD_MAXLINE] = {0};
        char args[] = ""; // Chess.exe's command line
        std::string dir = PsionDataDir();
        if (!has_psion_files(dir)) {
            fprintf(stderr, "Psion Chess (Chess.exe etc.) not found. Run "
                            "psion -d to download it or see data/README.md.\n");
            exit(1);
        }
        // Only the known files, to avoid running unverified software.
        std::string error;
        if (!CheckFiles(dir, PSION_FILES, PSION_FILE_COUNT, error)) {
            fprintf(stderr,
                    "Psion Chess in %s is not the version from "
                    "psion213.zip:\n%sSee data/README.md. Not running it.\n",
                    dir.c_str(), error.c_str());
            exit(1);
        }
        init_ocr();
        TIMER_AddTickHandler(count_cycles);
        snprintf(input_line, CMD_MAXLINE, "MOUNT C \"%s\"", dir.c_str());
        d->DoCommand(input_line);
        strcpy(input_line, "C:");
        d->DoCommand(input_line);
        strcpy(input_line, "CHESS.EXE");
        // Typed ahead: 'C' answers the title screen's question for the
        // graphics card (IBM colour card), '2' then sets 2-player mode.
        keyboard_buffer.SendKey(KBD_c);
        keyboard_buffer.SendKey(KBD_2);
        if (!(d->Execute(input_line, args))) {
            return false;
        }
        strcpy(input_line, "EXIT");
        d->DoCommand(input_line);
        return true;
    }

    static void start_input();

    void IO_Init() {
        setvbuf(stdin, NULL, _IONBF, 0);
        setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
        timeBeginPeriod(1); // makes Sleep() precise to 1 ms
        // Lines end in "\n", not "\r\n": GUIs on Windows accept that, and
        // GUIs elsewhere (e.g. running the engine under Wine) need it.
        _setmode(_fileno(stdout), _O_BINARY);
        _setmode(_fileno(stderr), _O_BINARY);
#endif
        start_input();
    }

#ifdef _WIN32
    // On Windows a thread reads stdin, so that the emulator never blocks
    // on input. (Checking a pipe for input without reading from it, as
    // the POSIX code below does, is unreliable there, e.g. under Wine.)
    static CRITICAL_SECTION input_lock;
    static std::queue<std::string> input_lines;
    static bool input_eof = false;
    static HANDLE input_event; // set when a line or the end is queued

    static void add_input_line(const std::string &line) {
        EnterCriticalSection(&input_lock);
        input_lines.push(line);
        LeaveCriticalSection(&input_lock);
        SetEvent(input_event);
    }

    // A console echoes what is typed relative to where the cursor was when
    // the read started, so output written while a read is pending (always,
    // with this thread) would make the echo jump back. Hence a console is
    // read key by key, and the thread echoes the keys itself.
    static void read_console(HANDLE in) {
        HANDLE out = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                 OPEN_EXISTING, 0, NULL);
        std::string line;
        for (;;) {
            INPUT_RECORD event;
            DWORD n;
            if (!ReadConsoleInputA(in, &event, 1, &n)) {
                return;
            }
            if (n == 0 || event.EventType != KEY_EVENT ||
                !event.Event.KeyEvent.bKeyDown) {
                continue;
            }
            char c = event.Event.KeyEvent.uChar.AsciiChar;
            const char *echo = NULL;
            std::string typed;
            if (event.Event.KeyEvent.wVirtualKeyCode == VK_RETURN ||
                c == '\r' || c == '\n') {
                add_input_line(line + "\n");
                line.clear();
                echo = "\r\n";
            } else if (c == '\b' || c == 127) {
                if (line.empty()) {
                    continue;
                }
                line.erase(line.size() - 1);
                echo = "\b \b";
            } else if (c == 26) { // Ctrl-Z: end of input
                return;
            } else if ((unsigned char)c >= 32) {
                line += c;
                typed = std::string(1, c);
                echo = typed.c_str();
            } else {
                continue;
            }
            if (out != INVALID_HANDLE_VALUE) {
                DWORD written;
                WriteConsoleA(out, echo, strlen(echo), &written, NULL);
            }
        }
    }

    static DWORD WINAPI input_thread(LPVOID) {
        HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
        DWORD mode;
        if (GetConsoleMode(in, &mode)) {
            read_console(in);
        } else {
            char line[65536];
            while (fgets(line, sizeof(line), stdin)) {
                add_input_line(line);
            }
        }
        EnterCriticalSection(&input_lock);
        input_eof = true;
        LeaveCriticalSection(&input_lock);
        SetEvent(input_event);
        return 0;
    }

    static void start_input() {
        InitializeCriticalSection(&input_lock);
        input_event = CreateEvent(NULL, FALSE, FALSE, NULL);
        CreateThread(NULL, 0, input_thread, NULL, 0, NULL);
    }

    // Returns true and a line of input if one is available; sets eof at
    // the end of the input.
    static bool read_input_line(std::string &line, bool &eof) {
        bool ok = false;
        EnterCriticalSection(&input_lock);
        if (!input_lines.empty()) {
            line = input_lines.front();
            input_lines.pop();
            ok = true;
        }
        eof = !ok && input_eof;
        LeaveCriticalSection(&input_lock);
        return ok;
    }

    // Blocks until a line of input (or the end of the input) is available.
    static void wait_for_input() {
        for (;;) {
            EnterCriticalSection(&input_lock);
            bool ready = !input_lines.empty() || input_eof;
            LeaveCriticalSection(&input_lock);
            if (ready) {
                return;
            }
            WaitForSingleObject(input_event, INFINITE);
        }
    }
#else
    static void start_input() {}

    /* Taken from fruit 2.1 source code */
    static bool input_available() {
        int val;
        fd_set set[1];
        struct timeval time_val[1];

        FD_ZERO(set);
        FD_SET(STDIN_FILENO, set);

        time_val->tv_sec = 0;
        time_val->tv_usec = 0;

        val = select(STDIN_FILENO + 1, set, NULL, NULL, time_val);
        return val > 0;
    }

    // Returns true and a line of input if one is available; sets eof at
    // the end of the input.
    static bool read_input_line(std::string &line, bool &eof) {
        char buf[65536];
        eof = false;
        if (!input_available()) {
            return false;
        }
        if (fgets(buf, sizeof(buf), stdin)) {
            line = buf;
            return true;
        }
        eof = feof(stdin) != 0;
        return false;
    }

    // Blocks until input (or the end of the input) is available.
    static void wait_for_input() {
        fd_set set[1];
        do {
            FD_ZERO(set);
            FD_SET(STDIN_FILENO, set);
        } while (select(STDIN_FILENO + 1, set, NULL, NULL, NULL) < 0 &&
                 errno == EINTR);
    }
#endif

    static bool illegal_move_seen = false;

    // Debug mode: stay in 2-player mode and read moves for both sides
    // from stdin, so the engine never thinks.
    static bool two_player() {
        return getenv("PSION_TWOPLAYER") != NULL;
    }

    // Offsets in Psion's data segment, found with memscan and find_state.py.
    const unsigned int MEM_BOARD = 0x28AC; // 64 bytes, a8..h8, a7..h7, ...
    const unsigned int MEM_SIDE = 0x725B;  // 00 White, FF Black to move
    const unsigned int MEM_PLY = 0x7260;   // word, counts the ponder move
    const unsigned int MEM_MODE = 0x7262;  // 80 in 2-player mode, else 00
    const unsigned int MEM_LEVEL = 0x725A; // 0B level 11, 0D Infinite
    const unsigned char LEVEL_11 = 0x0B, LEVEL_INFINITE = 0x0D;
    const unsigned int MEM_SEARCH_BOARD = 0x5B00; // 0x88 words, a8 first
    // Psion's own time management, in its seconds (search-internals.md,
    // "Psion's own time management").
    const unsigned int MEM_TARGET = 0x5A78;    // word, S
    const unsigned int MEM_HARD_LIMIT = 0x5A7A; // word, H
    const unsigned int MEM_SEARCH_TIME = 0x5A7C; // word, this search
    const unsigned int MEM_PONDER_TIME = 0x713C; // word, before ponderhit

    static bool read_state_at(unsigned int segment, PsionState &state) {
        unsigned int base = segment * 16;
        int f, r, white_kings = 0, black_kings = 0, unknown = 0;
        unsigned char side;
        if (base + 0x10000 > MEM_TotalPages() * 4096) {
            return false;
        }
        for (r = 0; r < 8; r++) {
            for (f = 0; f < 8; f++) {
                unsigned char v = mem_readb(base + MEM_BOARD + (7 - r) * 8 + f);
                char c = DecodeSquare(v);
                if ((c == 'P' || c == 'p') && (r == 0 || r == 7)) {
                    return false;
                }
                state.codes[f][r] = v;
                unknown += c == '?';
                white_kings += c == 'K';
                black_kings += c == 'k';
                state.board[f][r] = c;
            }
        }
        // A handful of unknown codes (promoted pieces) is resolved later;
        // many mean this is not Psion's board.
        if (white_kings != 1 || black_kings != 1 || unknown > 2) {
            return false;
        }
        state.unknown = unknown;
        side = mem_readb(base + MEM_SIDE);
        if (side != 0x00 && side != 0xFF) {
            return false;
        }
        state.white_to_move = side == 0x00;
        state.ply = mem_readw(base + MEM_PLY);
        state.counter = state.ply;
        if (state.ply > 2000) {
            return false;
        }
        // While pondering, the predicted reply is included in the ply
        // counter but not played on the board.
        state.pondering = (state.ply % 2 == 0) != state.white_to_move;
        if (state.pondering) {
            state.ply--;
        }
        state.segment = segment;
        return true;
    }

    // Psion's data segment is located once, while Psion shows the start
    // position (it always does when the adapter starts it), and is never
    // changed after that: memory holds other board-like data that a later
    // search could mistake for the game.
    static bool is_initial_state(unsigned int segment, PsionState &state) {
        return read_state_at(segment, state) && IsStartPosition(state.board) &&
               state.ply == 0;
    }

    bool ReadGameState(PsionState &state) {
        static unsigned int segment = 0;
        unsigned int s;
        if (segment) {
            return read_state_at(segment, state);
        }
        // DS is normally Psion's data segment when the screen is updated.
        s = SegValue(ds);
        if (s && is_initial_state(s, state)) {
            segment = s;
        } else {
            // The full scan is expensive, so do not repeat it too often.
            static unsigned int last_scan = 0;
            static bool scanned = false;
            if (scanned && GetTicks() - last_scan < 500) {
                return false;
            }
            scanned = true;
            last_scan = GetTicks();
            for (s = 1; s < 0xA000 && !segment; s++) {
                if (is_initial_state(s, state)) {
                    segment = s;
                }
            }
            if (!segment) {
                return false;
            }
        }
        say("Psion's data segment is %04X\n", segment);
        Nodes_Install(segment);
        return true;
    }

    // A memory state is accepted once it has been unchanged for this long
    // if no single move explains it (a new game, set-up mode, a resync).
    const unsigned int STABLE_MS = 200;
    // ... or this long if it differs from the last one by a complete move.
    // (Psion's board does not change during a search, but while Psion
    // plays a move it passes through states such as a piece lifted.)
    const unsigned int MOVE_STABLE_MS = 20;
    // ... or this long if it looks like Psion is still playing a move: only
    // the board changed, not the ply or the side to move, or pieces were
    // only removed (a piece is lifted). This takes longer when the
    // emulation runs slowly.
    const unsigned int MID_MOVE_STABLE_MS = 3000;
    // A complete move is accepted at once, though, once Psion has written
    // it: when it plays a move (its own or one typed), it first counts the
    // ply and then copies its whole board to MEM_BOARD twice, once with
    // the piece lifted and once with the move done (see
    // docs/search-internals.md, "Playing a move"). Castling, en passant
    // and promotions, which change more than two squares or the piece,
    // still wait for MOVE_STABLE_MS.
    static bool move_written(const PsionState &before, const PsionState &after,
                             const std::string &move) {
        if (after.counter == before.counter || Nodes_BoardCopying() ||
            move.size() != 4) {
            return false;
        }
        int ff = move[0] - 'a', fr = move[1] - '1';
        int tf = move[2] - 'a', tr = move[3] - '1';
        char p = toupper(before.board[ff][fr]);
        if (p == 'K' && abs(tf - ff) == 2) {
            return false; // castling
        }
        if (p == 'P' && tf != ff && before.board[tf][tr] == '.') {
            return false; // en passant
        }
        return true;
    }

    static PsionState known; // last accepted state
    static bool have_known = false;
    static bool settled = false; // memory showed the known state when
                                 // last read successfully

    // 2-player mode as Psion's memory shows it: within a tick of the key,
    // sooner than the screen.
    static bool two_player_flag() {
        return have_known &&
               mem_readb(known.segment * 16 + MEM_MODE) == 0x80;
    }

    static bool same_state(const PsionState &a, const PsionState &b) {
        return a.ply == b.ply && a.white_to_move == b.white_to_move &&
               memcmp(a.board, b.board, sizeof(a.board)) == 0;
    }

    // Whether after is before with some pieces removed and nothing else
    // changed. No move does that: the moving piece lands somewhere.
    static bool pieces_lifted(const char before[8][8], const char after[8][8]) {
        int f, r;
        bool removed = false;
        for (f = 0; f < 8; f++) {
            for (r = 0; r < 8; r++) {
                if (after[f][r] == before[f][r]) {
                    continue;
                }
                if (after[f][r] != '.') {
                    return false;
                }
                removed = true;
            }
        }
        return removed;
    }

    static char ocr_board_buf[8][8]; // last OCR'd board (for memscan)

    static bool promotion_in_progress();

    // The piece a code that DecodeSquare() does not know stands for in
    // state: the piece on a square with that code, or 0.
    static char known_code(const PsionState &state, unsigned char code) {
        int f, r;
        for (f = 0; f < 8; f++) {
            for (r = 0; r < 8; r++) {
                if (state.codes[f][r] == code && state.board[f][r] != '?' &&
                    state.board[f][r] != '.') {
                    return state.board[f][r];
                }
            }
        }
        return 0;
    }

    // The pieces on squares with unknown codes (see DecodeSquare(): a
    // promoted Black bishop, or a code the promotion prompt left). A code
    // in the last state accepted stands for the piece it had there. A new
    // one appears when Psion plays a move, its own or a typed one, and is
    // looked up on Psion's search board, which then holds the position
    // after that move. (A typed promotion gets there once the piece is
    // chosen; until then the square does not hold a piece of that colour,
    // and the state is not accepted yet.) After a takeback, which restores
    // a code a piece had before it moved, the position the takeback leads
    // to (expected) gives the piece. Afterwards cur.unknown counts only the
    // pieces taken from the search board.
    static bool resolve_unknown_squares(PsionState &cur,
                                        const PsionState *before,
                                        const char (*expected)[8]) {
        int f, r;
        if (!cur.unknown) {
            return true;
        }
        if (promotion_in_progress()) {
            return false; // the board is in flux until a piece is chosen
        }
        int looked_up = 0;
        for (f = 0; f < 8; f++) {
            for (r = 0; r < 8; r++) {
                if (cur.board[f][r] != '?') {
                    continue;
                }
                bool white = !(cur.codes[f][r] & 0x80);
                char c = before ? known_code(*before, cur.codes[f][r]) : 0;
                if (!c && expected && expected[f][r] != '.' &&
                    (isupper(expected[f][r]) != 0) == white) {
                    c = expected[f][r];
                }
                if (!c) {
                    c = DecodeSearchSquare(mem_readb(
                        cur.segment * 16 + MEM_SEARCH_BOARD +
                        32 * (7 - r) + 2 * f));
                    looked_up++;
                }
                if (c == '?' || c == '.' || (isupper(c) != 0) != white) {
                    return false;
                }
                cur.board[f][r] = c;
            }
        }
        cur.unknown = looked_up;
        return true;
    }

    // Set while takebacks are on their way: the number of moves left then.
    static int takeback_to = -1;
    static unsigned int takeback_since;

    // Set while the adapter sets up setup_start in Psion's set-up mode.
    static bool setting_up = false;
    static StartPosition setup_start;
    static bool in_setup_mode();
    static bool game_over_shown();
    static void search_speed(bool on);

    // A search, from pressing 'c' (or "go") until Psion starts to play its
    // move, for the diagnostics.
    static bool search_measured = false;
    static unsigned int search_start_ticks = 0;
    static double search_start_cycles = 0;
    static unsigned long long search_start_nodes = 0;

    static void search_started() {
        search_measured = true;
        search_start_ticks = GetTicks();
        search_start_cycles = emulated_cycles();
        search_start_nodes = Nodes_Count();
    }

    // Nodes since the last search started (also after it ended).
    static unsigned long search_nodes() {
        return (unsigned long)(Nodes_Count() - search_start_nodes);
    }

    static void search_ended() {
        if (search_measured) {
            search_measured = false;
            say("Searched %u ms, %.0f cycles, %lu nodes\n",
                GetTicks() - search_start_ticks,
                emulated_cycles() - search_start_cycles, search_nodes());
        }
    }

    // Track the game through Psion's memory. Returns true and sets move
    // when a new move has been played.
    static bool PollGameState(std::string &move) {
        static PsionState pending;
        static bool have_pending = false;
        static unsigned int pending_since = 0;
        PsionState cur;
        if (!ReadGameState(cur)) {
            // Psion flashes the kings to announce a draw or mate, which makes
            // every other read fail. So ignore failed reads: the state read in
            // between still has to stay unchanged for STABLE_MS (and settled
            // is kept, so that the emulation can be stopped after a mate).
            return false;
        }
        settled = have_known && same_state(cur, known);
        // Psion's board does not change during a search, so a change means
        // Psion has started to play its move: at full speed, as after M, so
        // that the states it passes through are as short as then.
        if (game_state.thinking && have_known &&
            memcmp(cur.board, known.board, sizeof(cur.board)) != 0) {
            search_speed(false);
            search_ended();
        }
        bool fresh = !have_pending || !same_state(cur, pending);
        if (fresh) {
            pending = cur;
            pending_since = GetTicks();
            have_pending = true;
        }
        if (setting_up) {
            // Only the position set up counts, once Psion has left set-up
            // mode. (Until then the side byte is the colour being set up.)
            if (GetTicks() - pending_since < STABLE_MS || in_setup_mode() ||
                cur.unknown || cur.white_to_move != setup_start.white ||
                memcmp(cur.board, setup_start.board, sizeof(cur.board))) {
                return false;
            }
            say("Position set up at ply %d\n", cur.ply);
            setting_up = false;
            game_state.start = setup_start;
            game_state.base_ply = cur.ply;
            game_state.moves.clear();
            known = cur;
            have_known = true;
            settled = true;
            return false;
        }
        // Before the board is compared with anything.
        Board takeback_board;
        bool takeback_target =
            takeback_to >= 0 && cur.ply == game_state.base_ply + takeback_to;
        if (takeback_target) {
            BoardAfter(game_state.start, game_state.moves, takeback_to,
                       takeback_board);
        }
        if (!resolve_unknown_squares(cur, have_known ? &known : NULL,
                                     takeback_target ? takeback_board
                                                     : NULL)) {
            return false;
        }
        // A piece looked up on the search board counts like one read here:
        // no promotion is in progress (no prompt cycles the square), so it
        // is the piece Psion has put there. This is how a promoted Black
        // bishop (98, a prompt code too) is read, which would otherwise
        // wait STABLE_MS instead of MOVE_STABLE_MS.
        std::string candidate;
        bool one_move =
            have_known &&
            DeriveMove(known.board, cur.board, known.white_to_move, candidate);
        bool written = one_move && !setting_up && takeback_to < 0 &&
                       move_written(known, cur, candidate);
        if (fresh && !written) {
            return false;
        }
        bool mid_move =
            have_known && ((cur.ply == known.ply &&
                            cur.white_to_move == known.white_to_move) ||
                           pieces_lifted(known.board, cur.board));
        // The position the takebacks lead to counts at once, like a move.
        if (takeback_target && !one_move && !cur.unknown &&
            !game_state.thinking) {
            one_move = memcmp(takeback_board, cur.board,
                              sizeof(takeback_board)) == 0;
            mid_move = mid_move && !one_move;
        }
        if (!written &&
            GetTicks() - pending_since < (one_move   ? MOVE_STABLE_MS
                                          : mid_move ? MID_MOVE_STABLE_MS
                                                     : STABLE_MS)) {
            return false;
        }
        // While the engine searches its own move, the side byte (and hence
        // the corrected ply) is unreliable but the board is not. So track
        // the game through board changes, counting plies from the last state
        // read while the engine was idle.
        // Once Psion has announced the end of the game, its ply counter goes
        // back one ply (with the side to move) on the same board.
        if (have_known &&
            memcmp(cur.board, known.board, sizeof(cur.board)) == 0 &&
            (game_state.thinking || game_over_shown() ||
             (cur.ply == known.ply &&
              cur.white_to_move == known.white_to_move))) {
            return false;
        }
        bool ok = have_known &&
                  DeriveMove(known.board, cur.board, known.white_to_move, move);
        if (!ok && cur.unknown) {
            return false; // only trust a looked-up piece if it explains a move
        }
        if (ok) {
            cur.ply = known.ply + 1;
            cur.white_to_move = !known.white_to_move;
        } else if (have_known && game_state.thinking) {
            return false; // transient state during the search
        } else {
            say("Synchronized at ply %d, %s to move\n", cur.ply,
                cur.white_to_move ? "White" : "Black");
            int n = cur.ply - game_state.base_ply;
            if (IsStartPosition(cur.board) && cur.ply == 0) {
                // A new game
                game_state.start = StandardStart();
                game_state.base_ply = 0;
                game_state.moves.clear();
            } else if (n >= 0 && n <= (int)game_state.moves.size()) {
                game_state.moves.resize(n);
            } else {
                game_state.moves.clear();
                if (!game_state.start.standard) {
                    // Where the game started is not known now: set up the
                    // position again.
                    game_state.start.board[0][0] = '?';
                }
            }
        }
        known = cur;
        have_known = true;
        return ok;
    }

    static bool white_to_move() {
        return have_known ? known.white_to_move
                          : game_state.moves.size() % 2 == 0;
    }

    // Last non-blank contents of each screen row (some rows blink).
    static std::string screen_rows[TEXT_HEIGHT];

    // Row 20: "SET-UP POSITION  WHITE" (or BLACK) in set-up mode.
    static bool in_setup_mode() {
        return screen_rows[20].find("SET-UP POSITION") != std::string::npos;
    }

    static bool game_over_text(const std::string &r) {
        return r.compare(0, 5, "DRAW ") == 0 ||
               r.compare(0, 10, "CHECKMATE ") == 0 ||
               r.compare(0, 10, "STALEMATE ") == 0;
    }

    // The board in memory when Psion showed the result: the text stays on
    // the screen a little after a takeback, so it counts only as long as
    // the board is the same. Psion flashes the kings then, which makes
    // every other read fail: the board is read once one works, unless a
    // key was pressed since the text appeared.
    static Board game_over_board;
    static bool game_over_board_set = false;
    static bool game_over_board_wanted = false;
    static unsigned int game_over_since = 0;
    static unsigned int last_key_ticks();

    static void read_game_over_board() {
        PsionState cur;
        if (!game_over_board_wanted) {
            return;
        }
        if (last_key_ticks() > game_over_since) {
            game_over_board_wanted = false;
        } else if (ReadGameState(cur) && !cur.unknown) {
            memcpy(game_over_board, cur.board, sizeof(Board));
            game_over_board_set = true;
            game_over_board_wanted = false;
        }
    }

    // "DRAW", "CHECKMATE" or "STALEMATE".
    static std::string game_over_result() {
        return screen_rows[20].substr(0, screen_rows[20].find(' '));
    }

    // Psion considers the game over in the position on its board: it
    // shows the result instead of "YOUR MOVE", and does not search.
    static bool game_over_shown() {
        read_game_over_board();
        return game_over_text(screen_rows[20]) && game_over_board_set &&
               have_known &&
               memcmp(known.board, game_over_board, sizeof(Board)) == 0;
    }

    // Row 6 names the players: "PLAYER PLAYER" in 2-player mode.
    static bool two_player_mode() {
        const std::string &r = screen_rows[6];
        return r.find("PLAYER") != std::string::npos &&
               r.find("PROGRAM") == std::string::npos;
    }

    // Whether Psion is in 2-player mode, as soon as memory shows it (the
    // screen follows a little later), or as the screen shows it.
    static bool in_two_player_mode() {
        return two_player_flag() || two_player_mode();
    }

    // The level used: Infinite, so that Psion only moves when told to
    // (MOVE-NOW), or at a mate or a single legal move. At that level,
    // though, a search that never reaches Psion's keyboard poll runs for
    // ever (when the moves of the first two plies repeat positions, see
    // docs/search-internals.md, "Repetitions in the search"). So MOVE-NOW
    // also sets the level in memory to 11, at which Psion moves after its
    // current iteration, and each search starts at Infinite again.
    // "LEVEL Infinite", or "LEVEL E Infinite" in easy mode.
    static bool level_ok() {
        const std::string &r = screen_rows[22];
        return r.compare(0, 6, "LEVEL ") == 0 &&
               r.find(" Infinite ") != std::string::npos;
    }

    static void set_level(unsigned char level) {
        if (have_known) {
            mem_writeb(known.segment * 16 + MEM_LEVEL, level);
        }
    }

    // In easy mode Psion does not ponder. (While pondering, it can hang
    // and stop reading the keyboard, e.g. in a locked pawn ending.)
    static bool easy_mode() {
        return screen_rows[22].compare(0, 8, "LEVEL E ") == 0;
    }

    // The bottom row as last drawn (screen_rows keeps old contents).
    static std::string bottom_row;

    // The piece to promote to, typed once Psion asks for it. Typed any
    // earlier, the letter would be taken as a command (Q is QUIT).
    static char pending_promotion = 0;
    static unsigned int promotion_since = 0;
    static bool promotion_prompt = false; // "PROMOTE TO Q,R,B,N ?" shown
    const unsigned int PROMOTION_TIMEOUT_MS = 3000;

    // In the interactive mode, a move typed has been sent to Psion, which
    // has not yet played it or shown ILLEGAL: further lines wait, or the
    // next move would be typed into this one.
    const unsigned int MOVE_IN_FLIGHT_MS = 3000;
    static bool move_in_flight = false;
    static unsigned int move_sent_ticks = 0;

    static bool move_pending() {
        if (move_in_flight &&
            GetTicks() - move_sent_ticks >= MOVE_IN_FLIGHT_MS) {
            move_in_flight = false;
        }
        return move_in_flight;
    }

    static void SendUciMove(const std::string &m) {
        illegal_move_seen = false;
        SendMove(white_to_move(), m[0] - 'a', m[1] - '1', m[2] - 'a',
                 m[3] - '1');
        pending_promotion = m.size() == 5 ? m[4] : 0;
        promotion_since = GetTicks();
    }

    static bool promotion_in_progress() {
        return pending_promotion || promotion_prompt;
    }

    static void SendPromotion() {
        if (!pending_promotion || !keyboard_buffer.Empty()) {
            return;
        }
        if (!promotion_prompt) {
            if (GetTicks() - promotion_since > PROMOTION_TIMEOUT_MS) {
                say("No promotion prompt\n");
                pending_promotion = 0;
            }
            return;
        }
        switch (pending_promotion) {
        case 'q':
            keyboard_buffer.SendKey(KBD_q);
            break;
        case 'r':
            keyboard_buffer.SendKey(KBD_r);
            break;
        case 'b':
            keyboard_buffer.SendKey(KBD_b);
            break;
        case 'n':
            keyboard_buffer.SendKey(KBD_n);
            break;
        }
        pending_promotion = 0;
        promotion_prompt = false;
    }

    static void say_board(char board[8][8]) {
        int f, r;
        for (r = 7; r >= 0; r--) {
            for (f = 0; f < 8; f++) {
                say("%c", board[f][r]);
            }
            say("\n");
        }
    }

    /* UCI */

    // The "Move Overhead" option: the time a move costs on the clock
    // besides Psion's thinking (playing the move, polling, the GUI, the
    // network). The default is about the median of what a move costs with
    // the engine alone, on an i5-1135G7: 10 ms.
    const unsigned int DEFAULT_MOVE_OVERHEAD_MS = 10;
    const unsigned int MAX_MOVE_OVERHEAD_MS = 5000;
    static unsigned int move_overhead_ms = DEFAULT_MOVE_OVERHEAD_MS;
    // The "Clock Buffer" option: no search leaves less than this on the
    // clock (besides the quarter of it), so that the clock settles at
    // the increment plus this when it runs low, not at 4/3 of the
    // increment: a margin for delays in fast games (0: off).
    const unsigned int DEFAULT_CLOCK_BUFFER_MS = 100;
    const unsigned int MAX_CLOCK_BUFFER_MS = 5000;
    // Time management with a clock (docs/implementation.md), with the
    // tuned values unless set by the "TM ..." options of --tm-options
    // (docs/time-management.md).
    static TimeParams time_params = DefaultTimeParams();
    struct TimeOption {
        const char *name;
        int TimeParams::*field;
        int min, max;
    };
    static const TimeOption TIME_OPTIONS[] = {
        {"TM Moves", &TimeParams::moves, 1, 200},
        {"TM Moves Sudden Death", &TimeParams::moves_sudden_death, 1, 200},
        {"TM Moves Slope", &TimeParams::moves_slope, 0, 1000},
        {"TM Moves Min", &TimeParams::moves_min, 1, 200},
        {"TM Increment", &TimeParams::increment, 0, 100},
        {"TM Scale", &TimeParams::scale, 50, 200},
        {"TM Target", &TimeParams::target, 10, 1000},
        {"TM Soft Stop", &TimeParams::soft_stop, 1, 100},
        {"TM Drop", &TimeParams::drop, 1, 240},
        {"TM Drop Extension", &TimeParams::drop_extension, 100, 1000},
        {"TM Max", &TimeParams::max, 100, 1000},
        {"TM Max Share", &TimeParams::max_share, 1, 100},
        {"TM Min Moves", &TimeParams::min_moves, 0, 100},
        {"TM Min Moves Window", &TimeParams::min_moves_window, 0, 1},
        {"TM Fail Low Max", &TimeParams::fail_low_max, 0, 1},
        {"TM Fail Low Cap", &TimeParams::fail_low_cap, 0, 1000},
        {"TM Window Cap", &TimeParams::window_cap, 0, 1000},
    };
    static const int TIME_OPTION_COUNT =
        sizeof(TIME_OPTIONS) / sizeof(TIME_OPTIONS[0]);
    // The "Cycles" option: "highest" (as fast as the host allows) or a fixed
    // number of emulated instructions per millisecond, as with --cycles.
    // (DOSBox's "cycles=max limit N" does not work here: its auto-adjust
    // then lowers the cycles far below N and does not raise them again.)
    // Higher fixed values than the host can reach slow the emulated clock
    // down; far higher ones (10 million) also hide the analysis.
    const unsigned int MAX_CYCLES = 1000000;

    // The speed of the emulated PC (0 for "highest"). A fixed speed applies
    // only from the 'c' that starts a search until MOVE-NOW: setting up
    // positions, entering moves and taking back run at full speed. (The
    // screen shows the search too late: it would run partly at full
    // speed.) (Set directly rather than through the CPU section,
    // whose Change_Config would also reset the CPU core.)
    static unsigned int search_cycles = 0;
    static bool search_speed_on = false;
    static Bit32s auto_cycles = 0; // where the auto-adjust was

    // The "Speed" option: with the cycles at "highest", a search runs at
    // this percentage of that speed, by running the emulated clock slower.
    // (Fewer cycles per emulated millisecond would not do: the screen and
    // the timers cost the host the same time per emulated millisecond
    // whatever the cycles, so half the cycles gives more than half the
    // speed.)
    static unsigned int speed_percent = 100;

    void SetSpeed(unsigned int percent) {
        speed_percent = percent;
    }

    static void dosbox_cycles(unsigned int cycles, unsigned int percent) {
        DOSBOX_SetSpeed(cycles == 0 ? percent : 100);
        CPU_CycleLimit = -1;
        if (cycles == 0) {
            if (!CPU_CycleAutoAdjust && auto_cycles > 0) {
                // Go on from where the auto-adjust was, not from the
                // fixed speed, from which it would take a while to rise.
                CPU_CycleMax = auto_cycles;
            }
            CPU_CycleAutoAdjust = true;
        } else {
            if (CPU_CycleAutoAdjust) {
                auto_cycles = CPU_CycleMax;
            }
            CPU_CycleAutoAdjust = false;
            CPU_CycleMax = (Bit32s)cycles;
        }
        // DOSBox goes on measuring the load at a fixed speed. Back to auto,
        // the idle time at a low speed would multiply the cycles (by up to
        // 10 after each search), until a millisecond of emulation takes
        // seconds.
        DOSBOX_ResetTicks();
    }

    // on: Psion has started a search; off: it is told to move, or done.
    static void search_speed(bool on) {
        if (on != search_speed_on) {
            search_speed_on = on;
            dosbox_cycles(on ? search_cycles : 0, on ? speed_percent : 100);
            say("Speed switch to %s at %d cycles (%s)\n",
                on ? "search" : "full", (int)CPU_CycleMax,
                CPU_CycleAutoAdjust ? "auto" : "fixed");
        }
    }

    // UCI_LimitStrength and UCI_Elo: a fixed speed for the strength asked
    // for. Switched off, the speed asked for with Cycles (or --cycles)
    // applies again.
    static bool limit_strength = false;
    static int uci_elo = DEFAULT_ELO;
    static unsigned int base_cycles = 0; // 0 for "highest"

    // In UCI mode: the speed of --cycles becomes the search speed.
    static void init_speed() {
        base_cycles = CPU_CycleAutoAdjust ? 0 : (unsigned int)CPU_CycleMax;
        search_cycles = base_cycles;
        search_speed_on = false;
        dosbox_cycles(0, 100);
    }

    static void apply_speed() {
        search_cycles = limit_strength ? EloCycles(uci_elo) : base_cycles;
        if (limit_strength) {
            say("UCI_Elo %d: ", uci_elo);
        }
        if (search_cycles) {
            say("Cycles: %u per ms while searching\n", search_cycles);
        } else if (speed_percent < 100) {
            say("Cycles: highest, at Speed %u%%\n", speed_percent);
        } else {
            say("Cycles: highest\n");
        }
        if (search_speed_on) {
            dosbox_cycles(search_cycles, speed_percent);
        }
    }
    // Pause after a key action before the screen is consulted again.
    const unsigned int ACTION_GAP_MS = 300;
    const unsigned int MOVE_TIMEOUT_MS = 5000;
    // Psion usually plays its move within 20 ms of MOVE-NOW, but one that
    // ends the game (a mate, or a draw by repetition or the fifty-move
    // rule) sometimes takes 150 to 300 ms: after this long its best move
    // is reported without waiting for it, if that move ends the game.
    const unsigned int GAME_END_WAIT_MS = 50;
    // Without a sign of thinking this long after 'c', a game over shown is
    // taken to be the reason.
    const unsigned int GAME_OVER_MS = 300;
    const int MAX_RETRIES = 3;
    const int MAX_TWO_PLAYER_PRESSES = 5;
    const unsigned int SYNC_TIMEOUT_MS = 20000;
    const unsigned int SETUP_TIMEOUT_MS = 10000;

    enum SearchState { SEARCH_NONE, SEARCH_RUNNING, SEARCH_HOLDING };
    enum SetupStage { SETUP_NONE, SETUP_ENTERING, SETUP_LEAVING };

    static struct {
        bool has_target;  // a position has been given
        bool unsupported; // ... but we cannot set it up
        StartPosition target_start;
        std::vector<std::string> target; // moves from target_start
        SetupStage setup;
        unsigned int setup_since;
        bool setup_keys_done; // Psion has taken the set-up keys
        bool new_game;        // ucinewgame: press '$' before setting
                              // up the next position
        bool move_added;      // Psion's move was added to the target
        bool readyok_pending;
        bool go_pending;
        SearchState search;
        bool infinite; // wait for "stop" (or "ponderhit") before bestmove
        bool ponder;   // "go ponder", until "ponderhit" or "stop"
        bool stop_received;
        unsigned int think_ms;       // 0: no limit in time
        int depth_limit;             // "go depth", 0 if none
        unsigned long nodes_limit;   // "go nodes", 0 if none
        int mate_limit;              // "go mate", 0 if none
        unsigned int ponderhit_ms;   // think_ms from "ponderhit" on
        bool clock_search;           // time_params apply: a clock, no
                                     // movetime or infinite
        long long allocated_ms;      // ClockTime()
        long long remaining_ms;      // the clock of the side to move
        bool clock_base_known;       // the clock at the first search
        long long clock_base_ms;     // with a clock in this game, and the
        int clock_base_move;         // move number then (for "TM Scale")
        unsigned char iteration;     // Nodes_Iteration() as last seen
        bool iteration_started;      // a new iteration since "go" or
        unsigned int iteration_ticks; // "ponderhit", and when
        bool target_reached;         // the target, from "go" or "ponderhit"
        bool min_moves_wait;         // then going on for "TM Min Moves"
        unsigned char wait_iteration; // in this iteration
        bool own_tm;                 // Psion's own time management
        unsigned int own_tm_fallback; // ... and MOVE-NOW after this
        unsigned int search_start;   // when "go" was received
        unsigned int thinking_start; // when Psion started to think
        bool movenow_sent;
        unsigned int movenow_ticks;
        std::string early_move; // reported before Psion played it
        bool below_window;           // when MOVE-NOW was pressed (see
        unsigned short below_alpha;  // Nodes_BelowWindow()), and the
        int below_depth;             // depth of that iteration
        std::string held_move; // found before "stop" in infinite mode
        bool last_info_sent;   // ... with its last info line at once
        unsigned int last_action;
        bool action_done;        // its effect seen: no need to wait
        bool two_player_pending; // '2' pressed after the engine moved
        bool two_player_by_flag; // ... seen in memory, not on the screen
        bool saw_program;        // the screen showed Psion thinking
        Board search_board;      // the position searched
        bool search_white;
        bool inflight;               // a position move has been sent
        size_t inflight_size;
        unsigned int inflight_since;
        int retries;
        bool level_set;
        std::string level_row;     // the level shown before a level key
        bool level_pending;        // ... until the screen changes
        int two_player_presses;    // '2' pressed without effect
        int easy_presses;          // 'e' pressed without effect
        std::string info_move;     // first move of the last info pv
        std::string info_ponder;   // ... and the second, to ponder on
        std::vector<std::string> info_pv; // ... and all of it
        bool info_mate;            // the score of the last info pv:
        int info_score;            // mate in moves or centipawns
        std::string info_bound;    // ... " lowerbound" after a fail high
        int info_depth;            // of the last info pv
        int info_seldepth;
        size_t sync_progress_size; // moves played when last checked
        unsigned int sync_progress_ticks;
    } uci;

    static void uci_send(const char *format, ...) {
        va_list args;
        va_start(args, format);
        vfprintf(stdout, format, args);
        va_end(args);
        fflush(stdout);
    }

    // An info line up to the score: depth, time, nodes (if counted) and
    // the score.
    static std::string info_head(bool mate, int score) {
        unsigned int time_ms = GetTicks() - uci.thinking_start;
        unsigned long nodes = search_nodes();
        std::string info;
        char buf[80];
        snprintf(buf, sizeof(buf), "info depth %d seldepth %d time %u",
                 uci.info_depth, uci.info_seldepth, time_ms);
        info = buf;
        if (nodes > 0) {
            snprintf(buf, sizeof(buf), " nodes %lu", nodes);
            info += buf;
            if (time_ms > 0) {
                snprintf(buf, sizeof(buf), " nps %lu",
                         (unsigned long)(nodes * 1000.0 / time_ms));
                info += buf;
            }
        }
        snprintf(buf, sizeof(buf), " score %s %d", mate ? "mate" : "cp", score);
        return info + buf;
    }

    // How long after "go" (or "ponderhit") Psion started to think: 0 if
    // it was thinking already, as after a ponder hit.
    static unsigned int setup_time() {
        return uci.thinking_start > uci.search_start
                   ? uci.thinking_start - uci.search_start
                   : 0;
    }

    // When a key was last pressed that can change the board: not 'c'
    // (compute) or 'm' (move now). Psion ignores a 'c' in a position it
    // considers over, and the result it shows then must still count.
    static unsigned int last_board_key = 0;
    static unsigned int last_key_ticks() {
        return last_board_key;
    }

    static void press(KBD_KEYS k) {
        keyboard_buffer.SendKey(k);
        uci.last_action = GetTicks();
        uci.action_done = false;
        if (k != KBD_c && k != KBD_m) {
            last_board_key = uci.last_action;
        }
    }

    static void press(KBD_KEYS modifier, KBD_KEYS k) {
        keyboard_buffer.SendKey(modifier, k);
        uci.last_action = GetTicks();
        uci.action_done = false;
        last_board_key = uci.last_action;
    }

    static bool uci_synced() {
        return !uci.has_target || uci.unsupported ||
               (SameStart(game_state.start, uci.target_start) &&
                game_state.moves == uci.target);
    }

    // A book move or a forced move counts fewer nodes than this (the board
    // set-up, and a few dozen moves made in some book positions: 73 to 131
    // in the opening).
    const unsigned long BOOK_MOVE_NODES = 200;

    // Ends the search: Psion plays the best move found so far. Whether
    // that move was below the window is kept from now, as Psion copies its
    // line again when it moves.
    static void press_move_now(unsigned int now) {
        search_speed(false);
        uci.below_window = Nodes_BelowWindow(uci.below_alpha);
        uci.below_depth = IterationDepth(Nodes_Iteration());
        press(KBD_m);
        set_level(LEVEL_11);
        uci.movenow_sent = true;
        uci.movenow_ticks = now;
    }

    static void send_last_info(const std::string &move);
    static void send_bestmove(const std::string &move);

    static void finish_search(const std::string &move) {
        search_speed(false);
        uci.search = SEARCH_NONE;
        game_state.thinking = false;
        if (uci.early_move.empty()) {
            send_bestmove(move);
        } else if (move != uci.early_move) {
            say("Psion played %s, not %s (reported already)\n", move.c_str(),
                uci.early_move.c_str());
        }
        uci.early_move.clear();
    }

    // The last line of the search, for the move Psion played.
    static void send_last_info(const std::string &move) {
        int alpha_cp;
        if (!uci.info_move.empty() && move != uci.info_move && move != "0000") {
            std::string info = info_head(uci.info_mate, uci.info_score);
            std::vector<std::string> pv = uci.info_pv;
            if (move.size() == 5 && uci.info_move.size() == 5 &&
                move.compare(0, 4, uci.info_move, 0, 4) == 0 &&
                CorrectPromotion(uci.search_board, uci.search_white, pv,
                                 move)) {
                // Psion shows a promotion without the piece, and the one
                // guessed was not the one played: the same line and score,
                // with the right piece, if all of the line still works.
                info += uci.info_bound + " pv";
                for (size_t i = 0; i < pv.size(); i++) {
                    info += " " + pv[i];
                }
                uci.info_move = move;
                uci.info_ponder = pv.size() > 1 ? pv[1] : "";
            } else {
                // Stopped by MOVE-NOW, Psion plays the best move found so
                // far, which it may not have displayed yet (also when the
                // line shown does not work with the piece it promotes to).
                // Each iteration starts by showing the previous best move,
                // and a new best one beats the last score shown: a lower
                // bound.
                info += " lowerbound pv " + move;
            }
            uci_send("%s\n", info.c_str());
        } else if (!uci.info_move.empty() && move == uci.info_move &&
                   search_nodes() > 0 && uci.below_window &&
                   ScoreCentipawns(uci.below_alpha, alpha_cp)) {
            // Stopped while the move played was below the window: its
            // first search in the iteration came back without a line, or
            // the root failed low and the search again has shown nothing
            // yet. Its score is at most the window's lower end, from the
            // iteration after that of the last line.
            uci.info_depth = uci.below_depth;
            uci.info_seldepth = std::max(uci.info_seldepth, uci.below_depth);
            std::string info = info_head(false, alpha_cp) +
                               " upperbound pv " + move;
            uci_send("%s\n", info.c_str());
        } else if (!uci.info_move.empty() && move == uci.info_move &&
                   search_nodes() > 0) {
            // The last line again, with the time and nodes of the whole
            // search.
            std::string info = info_head(uci.info_mate, uci.info_score) +
                               uci.info_bound + " pv";
            for (size_t i = 0; i < uci.info_pv.size(); i++) {
                info += " " + uci.info_pv[i];
            }
            uci_send("%s\n", info.c_str());
        } else if (uci.info_move.empty() && move != "0000") {
            // Psion showed no line: a book move (then the board was hardly
            // searched: a few dozen nodes at most), or a search stopped
            // before Psion showed anything. (A single legal move does get a
            // line: Psion searches it to depth 2 or 3 before playing it.)
            unsigned int time_ms = GetTicks() - uci.thinking_start;
            unsigned long nodes = search_nodes();
            if (nodes < BOOK_MOVE_NODES) {
                nodes = 1;
            }
            uci_send("info depth 1 time %u nodes %lu pv %s\n", time_ms, nodes,
                     move.c_str());
        }
    }

    // The last line of the search (unless sent already) and bestmove.
    static void send_bestmove(const std::string &move) {
        if (!uci.last_info_sent) {
            send_last_info(move);
        }
        uci.last_info_sent = false;
        if (move == uci.info_move && !uci.info_ponder.empty()) {
            uci_send("bestmove %s ponder %s\n", move.c_str(),
                     uci.info_ponder.c_str());
        } else {
            uci_send("bestmove %s\n", move.c_str());
        }
    }

    static void report_move(const std::string move) {
        if (uci.infinite && !uci.stop_received) {
            // The move is known: its line now, with the time and nodes it
            // took (a book move has none of its own), bestmove after "stop"
            // or "ponderhit".
            uci.held_move = move;
            uci.search = SEARCH_HOLDING;
            send_last_info(move);
            uci.last_info_sent = true;
        } else {
            finish_search(move);
        }
    }

    static void UciAnalysis();
    static void own_tm_ponderhit(unsigned int now);

    // Called when Psion plays a move during a search.
    static void UciEngineMoved(const std::string &move) {
        if (uci.search != SEARCH_RUNNING) {
            return;
        }
        game_state.thinking = false;
        press(KBD_2); // back to 2-player mode
        // That it worked shows in memory within a tick, also when Psion
        // moved before the screen showed it thinking (as when "stop" comes
        // right after "go ponder"); otherwise the next step would wait
        // ACTION_GAP_MS. Should memory show 2-player mode already, it is
        // left to the screen, as long as that showed Psion thinking.
        uci.two_player_by_flag = !two_player_flag();
        uci.two_player_pending = uci.two_player_by_flag || uci.saw_program;
        if (uci.has_target && !uci.unsupported) {
            uci.target.push_back(move);
            uci.move_added = true;
        }
        // Psion may have found the line for this move just now (e.g. a
        // mate it found at once): report that first.
        UciAnalysis();
        if (!uci.movenow_sent) {
            // Psion stopped by itself (its own time management, at its
            // hard limit), perhaps while the move played was below the
            // window, as after MOVE-NOW (see press_move_now()).
            uci.below_window = Nodes_BelowWindow(uci.below_alpha);
            uci.below_depth = IterationDepth(Nodes_Iteration());
        }
        report_move(move);
    }

    static const TimeOption *time_option(const std::string &name) {
        for (int i = 0; time_options && i < TIME_OPTION_COUNT; i++) {
            if (SameOptionName(name, TIME_OPTIONS[i].name)) {
                return &TIME_OPTIONS[i];
            }
        }
        return 0;
    }

    static void UciGo(const std::vector<std::string> &tokens) {
        GoParams go = ParseGo(tokens);
        if (!uci.has_target) {
            // No "position" yet: the start position.
            uci.has_target = true;
            uci.unsupported = false;
            uci.target_start = StandardStart();
            uci.target.clear();
            uci.sync_progress_size = game_state.moves.size();
            uci.sync_progress_ticks = GetTicks();
        }
        if (uci.move_added) {
            // A "go" without a new "position": the GUI's position is still
            // the one before Psion's last move, which is taken back.
            uci.move_added = false;
            uci.target.pop_back();
            uci.sync_progress_size = game_state.moves.size();
            uci.sync_progress_ticks = GetTicks();
        }
        if (uci.has_target && uci.unsupported) {
            uci_send("bestmove 0000\n");
            return;
        }
        // The side to move once the position has been set up.
        const StartPosition &start =
            uci.has_target ? uci.target_start : game_state.start;
        size_t plies =
            uci.has_target ? uci.target.size() : game_state.moves.size();
        bool white = start.white == (plies % 2 == 0);
        // The number of the move to be played, counted from the start
        // position (a FEN's move number is not kept).
        int move = (int)((plies + (start.white ? 0 : 1)) / 2 + 1);
        // The clock at the first search of the game: after "ucinewgame",
        // or when the game has gone back to before that search (a new
        // game without "ucinewgame").
        if ((white ? go.wtime_given : go.btime_given) &&
            (!uci.clock_base_known || move < uci.clock_base_move)) {
            uci.clock_base_known = true;
            uci.clock_base_ms = white ? go.wtime : go.btime;
            uci.clock_base_move = move;
        }
        long long base = uci.clock_base_known ? uci.clock_base_ms : -1;
        // A ponder search ends like an infinite one, unless "ponderhit"
        // comes first: then the time for the move counts from there.
        uci.infinite = go.infinite || go.ponder;
        uci.ponder = go.ponder;
        uci.ponderhit_ms = ThinkTime(go, white, move_overhead_ms, time_params,
                                     move, base, uci.clock_base_move);
        uci.think_ms = go.ponder ? 0 : uci.ponderhit_ms;
        uci.allocated_ms = ClockTime(go, white, time_params, move, base,
                                     uci.clock_base_move);
        uci.clock_search = uci.allocated_ms >= 0;
        uci.remaining_ms = white ? go.wtime : go.btime;
        uci.depth_limit = go.depth;
        uci.nodes_limit = (unsigned long)go.nodes;
        uci.mate_limit = go.mate;
        uci.stop_received = false;
        uci.go_pending = true;
        // The GUI's clock runs from now, including the time it takes to set
        // up the position.
        uci.search_start = GetTicks();
    }

    static void UciPosition(const std::vector<std::string> &tokens) {
        PositionRequest req = ParsePosition(tokens);
        uci.sync_progress_size = game_state.moves.size();
        uci.sync_progress_ticks = GetTicks();
        uci.has_target = true;
        uci.unsupported = !req.supported;
        uci.target_start = req.start;
        uci.target = req.moves;
        uci.move_added = false;
        uci.retries = 0;
        if (!req.supported) {
            uci_send("info string %s\n", req.error.c_str());
        }
    }

    // Commands kept back until the search has ended. A GUI may send the
    // next "position" and "go" right after "stop" (Polyglot does, after a
    // ponder miss), before the stopped search has sent its bestmove. The
    // commands after them wait too, to keep their order, except "stop" and
    // "ponderhit" while no "go" waits: they are for the current search.
    static std::vector<std::string> deferred_commands;

    static bool go_deferred() {
        for (size_t i = 0; i < deferred_commands.size(); i++) {
            std::vector<std::string> tokens =
                Tokenize(deferred_commands[i].c_str());
            if (!tokens.empty() && tokens[0] == "go") {
                return true;
            }
        }
        return false;
    }

    // A "position", "go" or "ucinewgame" waits while a search is running
    // or about to start.
    static bool must_wait(const std::vector<std::string> &tokens) {
        return !tokens.empty() &&
               (tokens[0] == "position" || tokens[0] == "go" ||
                tokens[0] == "ucinewgame") &&
               (uci.search != SEARCH_NONE || uci.go_pending);
    }

    // from_queue: a command from deferred_commands, now due.
    static void UciCommand(const char *line, bool from_queue = false) {
        std::vector<std::string> tokens = Tokenize(line);
        if (tokens.empty()) {
            return;
        }
        const std::string &cmd = tokens[0];
        bool for_search = (cmd == "stop" || cmd == "ponderhit") &&
                          !go_deferred();
        // A "go" during a search, before its bestmove or a "stop", is
        // against the protocol: deferred, it would take the "stop" meant
        // for the running search, which would then not end (a "go
        // infinite" never). The same for a second "go" after "stop".
        if (!from_queue && cmd == "go" && must_wait(tokens) &&
            uci.early_move.empty() &&
            (!uci.stop_received || go_deferred())) {
            uci_send("info string go ignored: a search is running\n");
            return;
        }
        if (!from_queue && cmd != "quit" && !for_search &&
            (!deferred_commands.empty() || must_wait(tokens))) {
            deferred_commands.push_back(line);
            return;
        }
        if (cmd == "uci") {
            if (!uci_mode) {
                init_speed();
            }
            uci_mode = true;
            uci_send("id name Psion Chess 2.13 (1985)\n");
            uci_send("id author Richard Lang\n");
            uci_send("option name Ponder type check default false\n");
            uci_send("option name Move Overhead type spin default %u min 0 "
                     "max %u\n",
                     DEFAULT_MOVE_OVERHEAD_MS, MAX_MOVE_OVERHEAD_MS);
            uci_send("option name Clock Buffer type spin default %u min 0 "
                     "max %u\n",
                     DEFAULT_CLOCK_BUFFER_MS, MAX_CLOCK_BUFFER_MS);
            // Not "max", a keyword of the option command: GUIs would read an
            // empty default.
            uci_send("option name Cycles type string default highest\n");
            uci_send("option name Speed type spin default 100 min 1 max 100\n");
            if (elo_options) {
                uci_send("option name UCI_LimitStrength type check default "
                         "false\n");
                uci_send("option name UCI_Elo type spin default %d min %d "
                         "max %d\n", DEFAULT_ELO, MIN_ELO, MAX_ELO);
            }
            TimeParams defaults = DefaultTimeParams();
            for (int i = 0; time_options && i < TIME_OPTION_COUNT; i++) {
                const TimeOption &o = TIME_OPTIONS[i];
                uci_send("option name %s type spin default %d min %d max %d\n",
                         o.name, defaults.*o.field, o.min, o.max);
            }
            uci_send("uciok\n");
        } else if (cmd == "isready") {
            if (uci.search != SEARCH_NONE) {
                uci_send("readyok\n");
            } else {
                uci.readyok_pending = true;
            }
        } else if (cmd == "ucinewgame") {
            // A new game in Psion ('$'), in the start position, which is
            // then also the position a "go" searches.
            uci.new_game = true;
            uci.sync_progress_size = game_state.moves.size();
            uci.sync_progress_ticks = GetTicks();
            uci.has_target = true;
            uci.unsupported = false;
            uci.target_start = StandardStart();
            uci.target.clear();
            uci.move_added = false;
            uci.retries = 0;
            uci.clock_base_known = false;
        } else if (cmd == "position") {
            if (uci.search == SEARCH_NONE) {
                UciPosition(tokens);
            }
        } else if (cmd == "go") {
            if (uci.search == SEARCH_NONE) {
                UciGo(tokens);
            }
        } else if (cmd == "ponderhit") {
            // The opponent played the move pondered on: a normal search
            // from now on (Psion goes on with the search it is doing).
            if (!uci.ponder) {
                return;
            }
            uci.ponder = false;
            uci.infinite = false;
            uci.think_ms = uci.ponderhit_ms;
            uci.search_start = GetTicks();
            uci.iteration_started = false;
            uci.target_reached = false;
            uci.min_moves_wait = false;
            if (uci.search == SEARCH_HOLDING) {
                finish_search(uci.held_move);
            } else if (uci.search == SEARCH_RUNNING && uci.own_tm &&
                       !uci.movenow_sent) {
                own_tm_ponderhit(uci.search_start);
            }
        } else if (cmd == "stop") {
            uci.stop_received = true;
            if (uci.go_pending) {
                // The search has not started yet (the position is still
                // being set up). After "go ponder" the GUI ignores the
                // move; otherwise Psion searches briefly once it can.
                if (uci.ponder) {
                    uci.go_pending = false;
                    uci.ponder = false;
                    uci_send("bestmove 0000\n");
                } else {
                    uci.infinite = false;
                    uci.think_ms = 1;
                    uci.clock_search = false;
                }
                return;
            }
            uci.ponder = false;
            if (uci.search == SEARCH_HOLDING) {
                finish_search(uci.held_move);
            } else if (uci.search == SEARCH_RUNNING && !uci.movenow_sent) {
                press_move_now(GetTicks());
            }
        } else if (cmd == "setoption") {
            std::string name, value;
            if (!ParseSetOption(tokens, name, value)) {
                return;
            }
            if (SameOptionName(name, "Move Overhead")) {
                char *end;
                long v = strtol(value.c_str(), &end, 10);
                if (value.empty() || *end || v < 0 ||
                    v > (long)MAX_MOVE_OVERHEAD_MS) {
                    uci_send("info string Move Overhead must be 0 to %u\n",
                             MAX_MOVE_OVERHEAD_MS);
                } else {
                    move_overhead_ms = (unsigned int)v;
                }
            } else if (SameOptionName(name, "Clock Buffer")) {
                char *end;
                long v = strtol(value.c_str(), &end, 10);
                if (value.empty() || *end || v < 0 ||
                    v > (long)MAX_CLOCK_BUFFER_MS) {
                    uci_send("info string Clock Buffer must be 0 to %u\n",
                             MAX_CLOCK_BUFFER_MS);
                } else {
                    time_params.buffer = (int)v;
                }
            } else if (SameOptionName(name, "Cycles")) {
                char *end;
                long v = strtol(value.c_str(), &end, 10);
                // "max" as before v1.26.
                if (SameOptionName(value, "highest") ||
                    SameOptionName(value, "max")) {
                    base_cycles = 0;
                    apply_speed();
                } else if (value.empty() || *end || v < 1 ||
                           v > (long)MAX_CYCLES) {
                    uci_send("info string Cycles must be highest or 1 to %u\n",
                             MAX_CYCLES);
                } else {
                    base_cycles = (unsigned int)v;
                    apply_speed();
                }
            } else if (SameOptionName(name, "Speed")) {
                char *end;
                long v = strtol(value.c_str(), &end, 10);
                if (value.empty() || *end || v < 1 || v > 100) {
                    uci_send("info string Speed must be 1 to 100\n");
                } else {
                    // Kept all the same: it applies once Cycles is
                    // highest again.
                    speed_percent = (unsigned int)v;
                    apply_speed();
                    if (base_cycles) {
                        uci_send("info string The value of Speed is ignored "
                                 "unless Cycles is highest\n");
                    }
                }
            } else if (elo_options &&
                       SameOptionName(name, "UCI_LimitStrength")) {
                if (SameOptionName(value, "true") ||
                    SameOptionName(value, "false")) {
                    limit_strength = SameOptionName(value, "true");
                    apply_speed();
                } else {
                    uci_send("info string UCI_LimitStrength must be true or "
                             "false\n");
                }
            } else if (const TimeOption *o = time_option(name)) {
                char *end;
                long v = strtol(value.c_str(), &end, 10);
                if (value.empty() || *end || v < o->min || v > o->max) {
                    uci_send("info string %s must be %d to %d\n", o->name,
                             o->min, o->max);
                } else {
                    time_params.*o->field = (int)v;
                }
            } else if (elo_options && SameOptionName(name, "UCI_Elo")) {
                char *end;
                long v = strtol(value.c_str(), &end, 10);
                if (value.empty() || *end || v < MIN_ELO || v > MAX_ELO) {
                    uci_send("info string UCI_Elo must be %d to %d\n",
                             MIN_ELO, MAX_ELO);
                } else {
                    uci_elo = (int)v;
                    apply_speed();
                }
            }
        } else if (cmd == "debug") {
            if (tokens.size() > 1) {
                verbose = tokens[1] == "on";
            }
        } else if (cmd == "quit") {
            exit(0);
        }
    }

    // Sets the level (see level_ok()), with 'l'.
    // Returns true once that is done.
    static bool level_set_check() {
        if (uci.level_set) {
            return true;
        }
        if (level_ok()) {
            say("Level Infinite\n");
            uci.level_set = true;
            return true;
        }
        const std::string &r = screen_rows[22];
        if (r.find("LEVEL") != std::string::npos) {
            uci.level_row = r;
            uci.level_pending = true;
            press(KBD_l);
        }
        return false;
    }

    // Switches easy mode on. Returns true once that is done, or when it
    // does not work.
    const int MAX_EASY_PRESSES = 4;
    static bool easy_check() {
        if (easy_mode()) {
            uci.easy_presses = 0;
            return true;
        }
        if (uci.easy_presses >= MAX_EASY_PRESSES) {
            return true;
        }
        uci.easy_presses++;
        press(KBD_e);
        return false;
    }

    // Sends an info line for a line of Psion's analysis, with its score
    // as an exact one or (bound " lowerbound") a lower bound.
    static void send_analysis(Analysis &a, const std::string &bound) {
        uci.info_depth = a.depth;
        uci.info_seldepth = a.seldepth;
        std::string info = info_head(a.mate, a.score) + bound + " pv";
        for (size_t i = 0; i < a.pv.size(); i++) {
            info += " " + a.pv[i];
        }
        uci_send("%s\n", info.c_str());
        uci.info_move = a.pv[0];
        uci.info_ponder = a.pv.size() > 1 ? a.pv[1] : "";
        uci.info_pv = a.pv;
        uci.info_mate = a.mate;
        uci.info_score = a.score;
        uci.info_bound = bound;
    }

    // Sends an info line for each line Psion has found during a search,
    // read from its memory: the line it would put on its analysis display
    // (which stays off), up to 8 moves.
    static void UciAnalysis() {
        MemoryPv p;
        while (Nodes_TakePv(p)) {
            if (uci.search != SEARCH_RUNNING || !uci.early_move.empty()) {
                continue;
            }
            if (p.kind == PV_FAIL_LOW) {
                // No root move reached the window: the score of this
                // iteration is at most its lower end, until the search
                // again (alpha = -infinity) shows a line. Psion would
                // still play the move of the last line.
                int alpha_cp;
                if (!uci.info_move.empty() &&
                    ScoreCentipawns(p.score, alpha_cp)) {
                    uci.info_depth = IterationDepth(p.iteration);
                    uci.info_seldepth =
                        std::max(uci.info_depth, (int)p.max_ply);
                    uci_send("%s upperbound pv %s\n",
                             info_head(false, alpha_cp).c_str(),
                             uci.info_move.c_str());
                }
                continue;
            }
            Analysis a;
            if (!MemoryAnalysis(p.score, p.moves, a)) {
                continue;
            }
            a.depth = IterationDepth(p.iteration);
            a.seldepth = std::max(a.depth, (int)p.max_ply);
            // The position searched: Psion may have played its move already.
            if (!CheckPv(uci.search_board, uci.search_white, a.pv)) {
                say("Memory line not used: %04X ...\n", p.moves[0]);
                continue;
            }
            if (p.kind == PV_FAIL_HIGH) {
                // The move searched reached the window's upper end: its
                // score is at least that, until its search again shows its
                // line. Psion would now play it.
                send_analysis(a, " lowerbound");
                continue;
            }
            // The end of the search shows the last line again. The same
            // line from a new iteration is shown: with steps of 2 the d = 1
            // search often confirms the line of the d = 3 one before it.
            if (a.pv == uci.info_pv && a.mate == uci.info_mate &&
                a.score == uci.info_score && a.depth == uci.info_depth &&
                uci.info_bound.empty()) {
                continue;
            }
            send_analysis(a, "");
        }
    }

    // Sets up uci.target_start in Psion's set-up mode: F3, then the keys
    // from SetupKeys() once the screen shows set-up mode, then F3 again to
    // leave it. PollGameState() sees when that has worked.
    static void begin_setup() {
        say("Setting up the position\n");
        uci.setup = SETUP_ENTERING;
        uci.setup_since = GetTicks();
        press(KBD_f3);
    }

    // Starts the game at uci.target_start: a new game, and then the set-up.
    // Set-up mode is only entered from a new game: SetupKeys() starts from
    // the start position, entered with Black to move Psion leaves it with
    // a side to move byte that is neither 00 nor FF, and in a game from an
    // earlier set-up it can fail.
    static void start_target_game() {
        if (uci.target_start.standard || !game_state.start.standard ||
            !game_state.moves.empty() || known.ply != 0) {
            press(KBD_leftshift, KBD_4); // '$': new game
        } else {
            begin_setup();
        }
    }

    static void setup_failed() {
        say("Set-up failed\n");
        uci_send("info string Cannot set up the position\n");
        uci.unsupported = true;
        uci.setup = SETUP_NONE;
        setting_up = false;
        press(KBD_leftshift, KBD_4); // leaves set-up mode: a new game
    }

    static void step_setup() {
        unsigned int now = GetTicks();
        if (uci.setup == SETUP_ENTERING) {
            if (!in_setup_mode()) {
                if (now - uci.setup_since > SETUP_TIMEOUT_MS) {
                    setup_failed();
                }
                return;
            }
            bool colour_white =
                screen_rows[20].find("WHITE") != std::string::npos;
            std::string keys = SetupKeys(uci.target_start, colour_white);
            for (size_t i = 0; i < keys.size(); i++) {
                static const char *chars = "UDLRce0kqrbnp";
                static const KBD_KEYS codes[] = {
                    KBD_up, KBD_down, KBD_left, KBD_right, KBD_c, KBD_e, KBD_0,
                    KBD_k,  KBD_q,    KBD_r,    KBD_b,     KBD_n, KBD_p};
                press(codes[strchr(chars, keys[i]) - chars]);
            }
            press(KBD_f3);
            setup_start = uci.target_start;
            setting_up = true;
            uci.setup = SETUP_LEAVING;
            uci.setup_since = now;
            uci.setup_keys_done = false;
        } else if (!setting_up) {
            uci.setup = SETUP_NONE; // done
        } else if (!uci.setup_keys_done) {
            // Called once the keys have been taken: the timeout runs from now.
            uci.setup_keys_done = true;
            uci.setup_since = now;
        } else if (bottom_row.find("ILLEGAL POSITION") != std::string::npos ||
                   now - uci.setup_since > SETUP_TIMEOUT_MS) {
            setup_failed();
        }
    }

    // Takes back the moves Psion has played beyond those of the target, all
    // at once (as after a ponder miss: the move pondered on and Psion's
    // reply).
    static void take_back() {
        std::vector<std::string> &moves = game_state.moves;
        size_t n = moves.size() - CommonMoves(moves, uci.target);
        takeback_to = (int)(moves.size() - n);
        takeback_since = GetTicks();
        for (size_t i = 0; i < n; i++) {
            press(KBD_t);
        }
    }

    // Set by UciStep when Psion is where the GUI wants it and has nothing
    // to do until the next command.
    static bool uci_done = false;

    // Whether "go depth", "go nodes" or "go mate" is reached (not before
    // "ponderhit", nor in an infinite search). The node count is checked
    // every tick, so the search goes on a little longer. "go mate n": a
    // line of this search mates in at most n moves, or with n < 0, is
    // mated in at most -n moves. Unlike the time,
    // these limits do not wait for Psion's first iteration: the GUI asked
    // for them, and Psion is searching once they are reached.
    // Whether the time for the move is up. With a clock: the target S,
    // extended after a drop, then on for more root moves, a move inside
    // the window or after a fail low, up to the maximum; or an iteration
    // has started after soft_stop of S (it would most likely not change
    // the move). See docs/implementation.md.
    // Psion's own time management (the default). The target is T, as
    // for the adapter's, and the hard limit 3 T, as Psion's own (at most
    // 3 S + 1), within the same shares of the remaining time as the
    // adapter's maximum. MOVE-NOW comes as a fallback a little later.
    const int OWN_TM_MAX = 300;
    const unsigned int OWN_TM_SLACK_MS = 30;
    // Psion's second: 19 ticks of the timer (search-internals.md, "The
    // clock"), at a clock factor of 1.
    const double PSION_SECOND_MS = 19 * 65536 * 1000.0 / PIT_TICK_RATE;
    // The longest hard limit, in Psion's seconds: its sums such as
    // S + 3 S/8, 3 S, and the time pondered plus the search time must
    // fit in a signed word.
    const double OWN_TM_MAX_SECONDS = 20000;

    struct OwnTimes {
        unsigned short target, limit; // in Psion's seconds
        double seconds_per_ms;        // Psion's seconds per real ms
        unsigned int fallback_ms;     // MOVE-NOW, after "go"/"ponderhit"
    };

    // Psion starts to think setup ms after "go" (or "ponderhit"); the
    // times count from then, as in MoveNowTime(). Sets the clock factor.
    static OwnTimes own_tm_times(unsigned int setup) {
        TimeParams tp = time_params;
        tp.max = OWN_TM_MAX;
        unsigned int t = ScaledThinkTime(uci.allocated_ms, uci.remaining_ms,
                                         move_overhead_ms, tp, 100);
        unsigned int h = MaxThinkTime(uci.allocated_ms, uci.remaining_ms,
                                      move_overhead_ms, tp);
        unsigned int charged = std::min(setup, MAX_SETUP_MS);
        double t0 = t > charged ? t - charged : 1;
        double h0 = h > charged ? h - charged : 1;
        // At a lower "Speed" the emulated clock runs slower than the
        // wall clock.
        double emulated = search_cycles == 0 ? speed_percent / 100.0 : 1;
        double k = std::max(
            std::min(authentic_clock_factor,
                     OWN_TM_MAX_SECONDS * PSION_SECOND_MS / (h0 * emulated)),
            1.0);
        TIMER_SetClockFactor(k);
        OwnTimes o;
        o.seconds_per_ms = k * emulated / PSION_SECOND_MS;
        o.target = (unsigned short)std::min(
            std::max(t0 * o.seconds_per_ms, 1.0), OWN_TM_MAX_SECONDS);
        o.limit = (unsigned short)std::min(
            std::max(h0 * o.seconds_per_ms, 1.0), OWN_TM_MAX_SECONDS);
        o.fallback_ms = MoveNowTime(h, setup) + OWN_TM_SLACK_MS;
        say("Psion's time management: target %u ms, limit %u ms (%u and "
            "%u of its seconds at a clock factor of %.0f)\n",
            t, h, o.target, o.limit, k);
        return o;
    }

    // "ponderhit" in a search with a clock: Psion goes on with the target
    // and the hard limit from now on, as after its own ponderhit: the time
    // pondered counts only for starting an iteration.
    static void own_tm_ponderhit(unsigned int now) {
        Nodes_ClearSearchTimeCap();
        if (!have_known) {
            return;
        }
        OwnTimes o = own_tm_times(0);
        unsigned int base = known.segment * 16;
        double pondered = (double)(now - uci.thinking_start) * o.seconds_per_ms;
        mem_writew(base + MEM_TARGET, o.target);
        mem_writew(base + MEM_HARD_LIMIT, o.limit);
        mem_writew(base + MEM_PONDER_TIME,
                   (Bit16u)std::min(pondered, (double)o.target));
        mem_writew(base + MEM_SEARCH_TIME, 0);
        uci.own_tm_fallback = o.fallback_ms;
    }

    static bool time_up(unsigned int now) {
        if (!uci.think_ms) {
            return false; // pondering, or no limit in time
        }
        if (uci.own_tm) {
            // Psion moves by itself; MOVE-NOW only if it has not by then.
            if (now - uci.search_start >= uci.own_tm_fallback) {
                say("Time up after %u ms: fallback of Psion's own time "
                    "management\n", now - uci.search_start);
                return true;
            }
            return false;
        }
        // Not before Psion has completed its first iteration, or
        // MIN_THINK_MS should that take longer.
        if (Nodes_CompletedIteration() == 0 &&
            now - uci.thinking_start < MIN_THINK_MS) {
            return false;
        }
        unsigned int setup = setup_time();
        unsigned int elapsed = now - uci.search_start;
        if (!uci.clock_search) {
            return elapsed >= MoveNowTime(uci.think_ms, setup);
        }
        int drop;
        bool drop_known = Nodes_FirstLineDrop(drop);
        int e = ExtensionPercent(time_params, drop_known, drop);
        if (elapsed >= MoveNowTime(ScaledThinkTime(uci.allocated_ms,
                                                   uci.remaining_ms,
                                                   move_overhead_ms,
                                                   time_params, e),
                                   setup)) {
            int done = Nodes_RootMovesDone();
            bool no_line = time_params.min_moves_window && !Nodes_HaveLine();
            bool fail_low_max = time_params.fail_low_max && Nodes_FailLowSeen();
            bool more = done < time_params.min_moves || no_line || fail_low_max;
            if (!uci.target_reached) {
                // An iteration that has searched its first move (the
                // previous best) but too few others, or with "TM Min
                // Moves Window" no move inside the window yet, gets the
                // time for them, up to the maximum. After a fail low
                // (all root moves searched) the count is that of the
                // search again with alpha = -infinity; with "TM Fail Low
                // Max" the iteration goes on until the maximum.
                uci.target_reached = true;
                uci.min_moves_wait =
                    (done >= 1 || (no_line && Nodes_FailLowOpen()) ||
                     fail_low_max) && more;
                uci.wait_iteration = Nodes_Iteration();
                if (uci.min_moves_wait) {
                    say("Target after %u ms with %d root moves "
                        "searched%s%s\n",
                        elapsed, done, no_line ? ", no line" : "",
                        Nodes_FailLowOpen() ? ", fail low"
                        : fail_low_max      ? ", failed low"
                                            : "");
                }
            }
            // After a fail low ("TM Fail Low Max") up to "TM Fail Low
            // Cap", and while no move is inside the window up to "TM
            // Window Cap", if larger than the maximum.
            unsigned int max_ms =
                fail_low_max ? FailLowMaxTime(uci.allocated_ms,
                                              uci.remaining_ms,
                                              move_overhead_ms, time_params)
                             : MaxThinkTime(uci.allocated_ms,
                                            uci.remaining_ms,
                                            move_overhead_ms, time_params);
            if (no_line) {
                max_ms = std::max(max_ms,
                                  WindowMaxTime(uci.allocated_ms,
                                                uci.remaining_ms,
                                                move_overhead_ms,
                                                time_params));
            }
            if (uci.min_moves_wait && more &&
                Nodes_Iteration() == uci.wait_iteration &&
                elapsed < MoveNowTime(max_ms, setup)) {
                return false;
            }
            say("Time up after %u ms: target %d%%%s%s%s\n", elapsed, e,
                drop_known && drop >= time_params.drop ? ", drop" : "",
                Nodes_FailLowOpen() ? ", fail low"
                : fail_low_max      ? ", failed low"
                                    : "",
                uci.min_moves_wait
                    ? (more ? ", min moves cut" : ", min moves done")
                    : "");
            return true;
        }
        if (uci.iteration_started &&
            uci.iteration_ticks - uci.search_start >=
                MoveNowTime(ScaledThinkTime(uci.allocated_ms,
                                            uci.remaining_ms,
                                            move_overhead_ms, time_params,
                                            time_params.soft_stop),
                            setup)) {
            say("Time up after %u ms: iteration %02X started after %u ms\n",
                elapsed, uci.iteration, uci.iteration_ticks - uci.search_start);
            return true;
        }
        return false;
    }

    static bool search_limit_reached() {
        if (uci.infinite) {
            return false;
        }
        return (uci.depth_limit > 0 &&
                DepthReached(uci.depth_limit, Nodes_CompletedIteration())) ||
               (uci.nodes_limit > 0 && search_nodes() >= uci.nodes_limit) ||
               (uci.mate_limit != 0 && !uci.info_pv.empty() && uci.info_mate &&
                (uci.mate_limit > 0
                     ? uci.info_score > 0 && uci.info_score <= uci.mate_limit
                     : uci.info_score < 0 &&
                           uci.info_score >= uci.mate_limit));
    }

    // Whether move, from the position searched, ends the game.
    static bool ends_game(const std::string &move) {
        if (move.empty() || !uci.has_target || uci.unsupported) {
            return false;
        }
        std::vector<std::string> moves = uci.target;
        moves.push_back(move);
        return !GameEnd(uci.target_start, moves).empty();
    }

    // Drives Psion towards the state the GUI asked for. Called every tick.
    static void UciStep() {
        unsigned int now = GetTicks();
        std::vector<std::string> &moves = game_state.moves;
        // The pause after an action ends early once its effect is seen: a
        // move entered appears in memory, '2' and a level key on the
        // screen.
        if (uci.inflight && moves.size() != uci.inflight_size) {
            uci.inflight = false;
            uci.retries = 0;
            uci.action_done = true;
        }
        if (takeback_to >= 0 && (int)moves.size() <= takeback_to) {
            takeback_to = -1;
            uci.action_done = true;
        }
        if (uci.two_player_pending &&
            (uci.two_player_by_flag ? two_player_flag() : two_player_mode())) {
            uci.two_player_pending = false;
            uci.action_done = true;
        }
        if (uci.level_pending && screen_rows[22] != uci.level_row) {
            uci.level_pending = false;
            uci.action_done = true;
        }
        bool idle = keyboard_buffer.Empty() &&
                    (uci.action_done || now - uci.last_action >= ACTION_GAP_MS);
        uci_done = false;
        if (uci.search == SEARCH_RUNNING) {
            unsigned char it = Nodes_Iteration();
            if (it != uci.iteration) {
                // A new iteration after a finished one (not the first,
                // which follows the pass over the root moves at 00).
                if (uci.iteration != 0) {
                    uci.iteration_started = true;
                    uci.iteration_ticks = now;
                }
                uci.iteration = it;
            }
            if (!two_player_mode()) {
                uci.saw_program = true;
            }
            if (!uci.saw_program && game_over_shown() &&
                now - uci.thinking_start >= GAME_OVER_MS) {
                // The result was shown too late for UciStep to see it
                // before the search: Psion ignored the 'c'.
                uci_send("info string Game over (Psion shows %s)\n",
                         game_over_result().c_str());
                report_move("0000");
            } else if (!uci.movenow_sent &&
                       (time_up(now) || search_limit_reached())) {
                press_move_now(now);
            } else if (uci.movenow_sent && uci.early_move.empty() &&
                       now - uci.movenow_ticks >= GAME_END_WAIT_MS &&
                       (!uci.infinite || uci.stop_received) &&
                       ends_game(uci.info_move)) {
                // The game is over with this move, so it does not matter
                // if Psion plays another one; the commands that follow wait
                // until it has.
                say("Reporting %s, which ends the game, before Psion plays it\n",
                    uci.info_move.c_str());
                uci.early_move = uci.info_move;
                send_bestmove(uci.early_move);
            } else if (uci.movenow_sent &&
                       now - uci.movenow_ticks > MOVE_TIMEOUT_MS) {
                say("Psion did not move\n");
                press(KBD_2);
                finish_search("0000");
            }
            return;
        }
        if (uci.search == SEARCH_HOLDING || !have_known || !idle ||
            pending_promotion) {
            return;
        }
        if (uci.setup != SETUP_NONE) {
            // Before anything else: in set-up mode most keys place pieces.
            uci.sync_progress_ticks = now;
            step_setup();
            return;
        }
        if (!level_set_check() || !easy_check()) {
            return;
        }
        if (!uci_synced()) {
            // Give up if setting up the position makes no progress, rather
            // than leave the GUI waiting for readyok.
            if (moves.size() != uci.sync_progress_size) {
                uci.sync_progress_size = moves.size();
                uci.sync_progress_ticks = now;
            } else if (now - uci.sync_progress_ticks > SYNC_TIMEOUT_MS) {
                // The same message as when the retries run out first.
                if ((uci.inflight || uci.retries > 0) &&
                    moves.size() < uci.target.size()) {
                    uci_send("info string Psion does not accept %s\n",
                             uci.target[moves.size()].c_str());
                } else {
                    uci_send("info string Cannot set up the position\n");
                }
                uci.unsupported = true;
                return;
            }
            if (uci.new_game) {
                uci.new_game = false;
                if (!moves.empty()) {
                    press(KBD_leftshift, KBD_4); // '$': new game
                    return;
                }
            }
            if (!in_two_player_mode() && takeback_to < 0 &&
                SameStart(game_state.start, uci.target_start) &&
                PlanSync(moves, uci.target) == SYNC_TAKEBACK) {
                // Psion takes back moves also when it considers the game
                // over and ignores '2', e.g. after a mate it played while
                // pondering.
                take_back();
                return;
            }
            if (!in_two_player_mode()) {
                // Once Psion considers the game over (e.g. it announced a
                // draw) it ignores '2'; only a new game helps then.
                if (++uci.two_player_presses > MAX_TWO_PLAYER_PRESSES) {
                    say("Psion does not switch to 2-player mode, starting a new game\n");
                    uci.two_player_presses = 0;
                    press(KBD_leftshift, KBD_4);
                } else {
                    press(KBD_2);
                }
                return;
            }
            uci.two_player_presses = 0;
            if (!SameStart(game_state.start, uci.target_start)) {
                start_target_game();
                return;
            }
            if (moves.size() < uci.target.size() && game_over_shown()) {
                // Psion ends the game e.g. at a threefold repetition and
                // takes no more moves: no use waiting for the timeouts.
                uci_send("info string Psion does not accept %s: game over "
                         "(Psion shows %s)\n",
                         uci.target[moves.size()].c_str(),
                         game_over_result().c_str());
                uci.unsupported = true;
                uci.inflight = false;
                return;
            }
            if (uci.inflight) {
                if (moves.size() != uci.inflight_size) {
                    uci.inflight = false;
                    uci.retries = 0;
                } else if (illegal_move_seen ||
                           now - uci.inflight_since > MOVE_TIMEOUT_MS) {
                    say("Psion did not play %s; it shows \"%s\"\n",
                        uci.target[moves.size()].c_str(),
                        screen_rows[20].c_str());
                    uci.inflight = false;
                    if (++uci.retries > MAX_RETRIES) {
                        uci_send("info string Psion does not accept %s\n",
                                 uci.target[moves.size()].c_str());
                        uci.unsupported = true;
                    }
                }
                return;
            }
            switch (PlanSync(moves, uci.target)) {
            case SYNC_SEND_MOVE:
                SendUciMove(uci.target[moves.size()]);
                uci.last_action = now;
                last_board_key = now;
                uci.action_done = false;
                uci.inflight = true;
                uci.inflight_size = moves.size();
                uci.inflight_since = now;
                break;
            case SYNC_TAKEBACK:
                // Not again while the last takeback is under way: at a low
                // speed it can take longer than ACTION_GAP_MS to show, and
                // more plies would go.
                if (takeback_to < 0 ||
                    now - takeback_since > MOVE_TIMEOUT_MS) {
                    take_back();
                }
                break;
            case SYNC_NEW_GAME:
                if (uci.target_start.standard) {
                    press(KBD_leftshift, KBD_4);
                } else {
                    start_target_game();
                }
                break;
            case SYNC_DONE:
                break;
            }
            return;
        }
        if (uci.readyok_pending) {
            uci.readyok_pending = false;
            uci_send("readyok\n");
        }
        if (uci.go_pending && uci.has_target && uci.unsupported) {
            // The position could not be set up after "go" was received.
            uci.go_pending = false;
            uci_send("bestmove 0000\n");
        }
        // A mate or stalemate is seen from the position itself, without
        // waiting for Psion to show it: a slow machine may still be about
        // to draw the text when "go" comes, and the 'c' pressed then would
        // be ignored.
        std::string over = uci.go_pending && uci.has_target && !uci.unsupported
                               ? GameOver(uci.target_start, uci.target)
                               : "";
        if (uci.go_pending && (!over.empty() || game_over_shown())) {
            // No move to play: answered at once (or once "stop" comes)
            // instead of after a search Psion would not do.
            uci.go_pending = false;
            uci.info_move.clear();
            uci.info_ponder.clear();
            uci.info_pv.clear();
            uci.info_bound.clear();
            if (over.empty()) {
                uci_send("info string Game over (Psion shows %s)\n",
                         game_over_result().c_str());
            } else {
                uci_send("info string Game over (%s)\n",
                         over == "CHECKMATE" ? "checkmate" : "stalemate");
            }
            report_move("0000");
        }
        if (uci.go_pending) {
            uci.go_pending = false;
            search_speed(true);
            uci.own_tm = authentic_tm && uci.clock_search &&
                         (!uci.infinite || uci.ponder);
            Nodes_ClearSearchTimeCap();
            if (uci.own_tm) {
                OwnTimes t = own_tm_times(GetTicks() - uci.search_start);
                Nodes_SetSearchTimes(t.target, t.limit);
                uci.own_tm_fallback = t.fallback_ms;
                if (uci.ponder) {
                    // Psion ponders by itself with the stops off (DS:5A6B
                    // without bit 80): steps of 2 from 3 S/32 on, and no
                    // move. Here the time of the search stays at most S/4,
                    // which gives the same steps without reaching a stop;
                    // the stops apply from "ponderhit" on.
                    Nodes_CapSearchTime(t.target / 4);
                }
            } else {
                Nodes_ClearSearchTimes();
            }
            set_level(uci.own_tm ? LEVEL_11 : LEVEL_INFINITE);
            press(KBD_c);
            search_started();
            uci.thinking_start = GetTicks();
            game_state.thinking = true;
            uci.search = SEARCH_RUNNING;
            uci.last_info_sent = false;
            Nodes_ClearPv(); // lines from an earlier search
            uci.info_move.clear();
            uci.info_ponder.clear();
            uci.info_pv.clear();
            uci.info_bound.clear();
            uci.info_depth = 0;
            uci.info_seldepth = 0;
            uci.movenow_sent = false;
            uci.early_move.clear();
            uci.below_window = false;
            uci.iteration = 0;
            uci.iteration_started = false;
            uci.target_reached = false;
            uci.min_moves_wait = false;
            uci.saw_program = false;
            memcpy(uci.search_board, known.board, sizeof(uci.search_board));
            uci.search_white = white_to_move();
        }
        uci_done = uci.search == SEARCH_NONE && !uci.readyok_pending &&
                   deferred_commands.empty();
    }

    // While Psion waits for the GUI (it is not searching), the emulation is
    // stopped until the next command, which saves a CPU core. Psion's own
    // clock stands still meanwhile, which does not matter: the adapter
    // keeps the time. Psion is only idle once the effect of the last key
    // has been seen (or else ACTION_GAP_MS has passed since it, enough to
    // handle it); then memory must show the known state for a few frames
    // more, so that the screen is up to date.
    const unsigned int FREEZE_DELAY_MS = 50;

    static void freeze_when_idle() {
        static unsigned int quiet_since = 0;
        static bool quiet = false;
        // As in UciStep: after the '2' pressed when Psion has moved, its
        // effect is seen at once, so in a fast game the emulation stops
        // while the opponent thinks, not ACTION_GAP_MS later.
        if (!uci_done || !settled || pending_promotion ||
            !keyboard_buffer.Empty() ||
            (!uci.action_done &&
             GetTicks() - uci.last_action < ACTION_GAP_MS)) {
            quiet = false;
            return;
        }
        if (!quiet) {
            quiet = true;
            quiet_since = GetTicks();
            return;
        }
        if (GetTicks() - quiet_since < FREEZE_DELAY_MS) {
            return;
        }
        wait_for_input();
        DOSBOX_ResetTicks();
        quiet = false;
    }

    void ProcessScreen(
        unsigned char pixels[SCREEN_BPP * SCREEN_WIDTH * SCREEN_HEIGHT]) {
        char(&board)[8][8] = ocr_board_buf;
        char txt_buf[TEXT_HEIGHT][TEXT_WIDTH];
        unsigned int i;
        ocr(txt_buf, (unsigned char *)pixels);
        for (i = 0; i < (unsigned int)TEXT_HEIGHT; i++) {
            std::string row(txt_buf[i], TEXT_WIDTH);
            if (row.find_first_not_of(' ') != std::string::npos) {
                if (i == 20 && row != screen_rows[i]) {
                    game_over_board_set = false;
                    game_over_board_wanted = game_over_text(row);
                    game_over_since = GetTicks();
                }
                screen_rows[i] = row;
            }
        }
        std::string row(txt_buf[24], TEXT_WIDTH);
        bottom_row = row;
        if (MemScan_Enabled()) {
            ocr_board(board, (unsigned char *)pixels);
            // memscan uses the screen as ground truth
            static bool start_snapshot_taken = false;
            if (!start_snapshot_taken && game_state.moves.empty() &&
                IsStartPosition(board)) {
                start_snapshot_taken = true;
                MemScan_Snapshot(board);
            }
        }
        // The bottom row also shows prompts and errors.
        promotion_prompt = row.find("PROMOTE TO") != std::string::npos;
        if (!illegal_move_seen && row.find("ILLEGAL") != std::string::npos) {
            say("Illegal move!\n");
            illegal_move_seen = true;
            move_in_flight = false;
            ResetCursor();
        }
    }

    // Polls Psion's memory for new moves. The screen is not redrawn when
    // nothing changes, so this runs from the event loop instead.
    static void CheckGameState() {
        static unsigned int last_poll = 0;
        std::string move;
        unsigned int i;
        if (GetTicks() - last_poll < 10) {
            return;
        }
        last_poll = GetTicks();
        read_game_over_board();
        if (!PollGameState(move)) {
            return;
        }
        illegal_move_seen = false;
        move_in_flight = false;
        game_state.moves.push_back(move);
        for (i = 0; i < game_state.moves.size(); i++) {
            say("%s ", game_state.moves[i].c_str());
        }
        say("\n");
        say_board(known.board);
        say("Ply %d, %s to move%s\n", known.ply,
            known.white_to_move ? "White" : "Black",
            known.pondering ? ", pondering" : "");
        if (MemScan_Enabled()) {
            MemScan_Snapshot(ocr_board_buf);
        }
        if (uci_mode) {
            UciEngineMoved(move);
            return;
        }
        if (two_player()) {
            return;
        }
        // The user plays White.
        game_state.thinking = !known.white_to_move;
        if (game_state.thinking) {
            say("Thinking!\n");
            keyboard_buffer.SendKey(KBD_c);
            search_started();
        } else {
            say("Stopped thinking!\n");
            keyboard_buffer.SendKey(KBD_2);
        }
    }

    // In the interactive mode, lines read while Psion thinks (or a move
    // is in flight): they are carried out on the user's turn, in order
    // (except "quit").
    static std::vector<std::string> held_lines;

    // At the end of the input in the interactive mode, the program exits
    // once Psion has had nothing to do for this long: so that it still
    // replies to the last move (the keys of a move take a moment to show).
    const unsigned int EOF_IDLE_MS = 1000;
    static bool input_ended = false;
    static unsigned int idle_since = 0;

    static void exit_when_idle() {
        bool idle = settled && !game_state.thinking && !move_pending() &&
                    held_lines.empty() && keyboard_buffer.Empty() &&
                    !promotion_in_progress();
        if (!idle) {
            idle_since = GetTicks();
        } else if (GetTicks() - idle_since >= EOF_IDLE_MS) {
            exit(0);
        }
    }

    static void interactive_line(const std::string &line) {
        std::string move(line);
        move.erase(move.find_last_not_of(" \r\n") + 1);
        if (line.compare(0, 3, "uci") == 0) {
            UciCommand(line.c_str());
        } else if (IsMoveString(move)) {
            SendUciMove(move);
            move_in_flight = true;
            move_sent_ticks = GetTicks();
        }
    }

    void ProcessConsole() {
        std::string line;
        bool eof = false;
        if (uci_mode && !deferred_commands.empty() &&
            !must_wait(Tokenize(deferred_commands.front().c_str()))) {
            line = deferred_commands.front();
            deferred_commands.erase(deferred_commands.begin());
            UciCommand(line.c_str(), true);
        } else if (!uci_mode && !game_state.thinking && !move_pending() &&
                   !held_lines.empty()) {
            line = held_lines.front();
            held_lines.erase(held_lines.begin());
            interactive_line(line);
        } else if (read_input_line(line, eof)) {
            std::vector<std::string> tokens = Tokenize(line.c_str());
            if (uci_mode) {
                UciCommand(line.c_str());
            } else if (tokens.size() == 1 && tokens[0] == "quit") {
                exit(0);
            } else if (game_state.thinking || move_pending() ||
                       !held_lines.empty()) {
                held_lines.push_back(line);
            } else {
                interactive_line(line);
            }
        } else if (eof && uci_mode) {
            exit(0);
        } else if (eof && !input_ended) {
            input_ended = true;
            idle_since = GetTicks();
        }
        CheckGameState();
        SendPromotion();
        if (uci_mode) {
            UciAnalysis();
            UciStep();
        } else if (input_ended) {
            exit_when_idle();
        }
        keyboard_buffer.ProcessKeys();
        if (uci_mode) {
            freeze_when_idle();
        }
    }

} // namespace psion
