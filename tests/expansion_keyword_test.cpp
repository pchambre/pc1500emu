// Copyright (c) 2026 Paul Chambre. Licensed under the Apache License,
// Version 2.0 -- see LICENSE.
//
// In-process regression coverage for the PC1500-PSOC5 expansion ROM's
// custom-keyword dispatch (rom.asm, built externally into rom_8800.bin),
// specifically the shared KEYWORD_RETURN tail every keyword (SDLS/SFMT/etc.)
// ends with. Exists because diagnosing KEYWORD_RETURN's return-to-idle
// behavior by hand -- driving a live, visible pc1500emu.exe over the FIFO
// pipe, sleeping an empirically-guessed number of milliseconds between each
// step, eyeballing ASCII-art LCD dumps -- has repeatedly cost real time to
// real mistakes (a presskey/trace/releasekey sequence that let one held key
// get "seen" twice by the ROM; a huge trace file silently truncated by a
// PowerShell variable read instead of erroring) across several sessions
// without actually finding the root cause. This boots a real ROM1.BIN plus
// the built expansion ROM entirely in-process -- no SDL window, no FIFO, no
// wall-clock sleeps -- so the exact same keystroke sequence a human would
// type reproduces deterministically in well under a second, following the
// precedent already established by basic_load_roundtrip_test.cpp's
// BootedMachine/bootAndSettle() pattern and testBreakStopsRunningProgram's
// own inline charToTapActions-driven typing helper.
//
// Needs a real PC-1500 ROM dump and the built expansion ROM, neither of
// which ship in this repo (Sharp's ROM is copyrighted; the expansion ROM is
// built from a sibling PSoC Creator project). Skips (prints a message,
// exits 0) if they're not present at their known location on this machine,
// matching every other ROM-dependent test here.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <exception>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>
#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>
#endif

#include "basic_text.h"
#include "bus.h"
#include "keyboard.h"
#include "lcd.h"
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
#include "basic_xlate.h"  // the firmware's own (testBasicXlateChunks)
#include "kbd_seq.h"      // ...and its key sequencer (testKbdLayouts)
#include "help.h"         // ...and HELP's viewer (testHelp)
#endif
#include "lh5801.h"
#include "text_loader.h"

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                \
  do {                                                              \
    if (!(cond)) {                                                  \
      std::printf("FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
      g_failures++;                                                 \
    }                                                                \
  } while (0)

// Must match src/host/main.cpp's kCyclesPerFrame/kCyclesPerTimerTick, same
// reasoning as basic_load_roundtrip_test.cpp's own copy of these constants.
constexpr int kCyclesPerFrame = 1300000 / 60;
constexpr int kCyclesPerTimerTick = 8;

// BASIC's stable idle/ready-prompt address (HLT-based) -- confirmed via
// live entertrace in an earlier session, and already relied on by
// basic_load_roundtrip_test.cpp's testBreakStopsRunningProgram. SDLS's own
// internal KEYSCAN_WAIT blocking loop also settles here while waiting for a
// key (confirmed live: KEYSCAN_WAIT's "nothing pressed yet" wait cycles
// through the same shared HLT/wake point as the top-level idle loop), so
// this single condition detects both "genuinely idle" and "a keyword is
// blocked waiting for its own next keypress".
constexpr uint16_t kIdleAddr = 0xE2AA;

// ERL -- BASIC's own "error number when occurred" system variable, per
// known_symbols.cpp. Shared by every ERROR-raising test below.
constexpr uint16_t kErlAbs = 0x789B;

// A file in the CE-158's format (2026-12-30, the firmware's ce158_file.h).
std::vector<uint8_t> ce158File(uint8_t type, const std::string& name, uint16_t load, uint16_t last,
                               const std::vector<uint8_t>& bytes) {
  std::vector<uint8_t> f(27, 0);
  f[0] = 0x01;
  f[1] = type;
  std::copy_n("COM", 3, f.begin() + 2);
  std::copy(name.begin(), name.end(), f.begin() + 5);
  const size_t n = bytes.size() - 1;
  const uint16_t words[3] = {load, static_cast<uint16_t>(n), last};
  for (int i = 0; i < 3; i++) {
    f[0x15 + 2 * i] = static_cast<uint8_t>(words[i] >> 8);
    f[0x16 + 2 * i] = static_cast<uint8_t>(words[i]);
  }
  f.insert(f.end(), bytes.begin(), bytes.end());
  return f;
}

// The BASIC program in one, its FFH back at the end; empty if it isn't one
// or its length is wrong.
std::vector<uint8_t> ce158Program(const std::vector<uint8_t>& f) {
  if (f.size() <= 27 || f[0] != 0x01 || f[1] != 0x40 || f[2] != 'C' || f[3] != 'O' || f[4] != 'M') return {};
  if (static_cast<size_t>(f[0x17] << 8 | f[0x18]) + 1 != f.size() - 27) return {};
  std::vector<uint8_t> p(f.begin() + 27, f.end());
  p.push_back(0xFF);
  return p;
}

std::vector<uint8_t> readFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

fs::path makeTempTestDir(const char* name) {
  fs::path dir = fs::temp_directory_path() / name;
  std::error_code ec;
  fs::remove_all(dir, ec);  // clean slate if a previous run left it behind
  fs::create_directories(dir);
  return dir;
}

// Same logic as main.cpp's "displaytext" FIFO command and
// basic_load_roundtrip_test.cpp's readDisplayText(): the ROM's own 80-byte
// LCD text buffer (7BB0H-7BFFH), read as ASCII up to its 0DH terminator.
// This is the *editor's* logical view of the current line -- what's
// actually about to be tokenized/submitted -- as opposed to the real
// rendered VRAM, and is exactly where the reported "SDLS MEM" concatenation
// bug shows up: it's captured *during typing*, before Enter is pressed.
std::string readDisplayBuffer(pc1500::Bus& bus) {
  constexpr uint16_t kDisplayTextBufBase = 0x7BB0;
  constexpr int kDisplayTextBufLen = 80;
  std::string text;
  for (int i = 0; i < kDisplayTextBufLen; i++) {
    uint8_t b = bus.readME0(static_cast<uint16_t>(kDisplayTextBufBase + i));
    if (b == 0x0D) break;
    text += (b >= 0x20 && b < 0x7F) ? static_cast<char>(b) : '?';
  }
  return text;
}

// Boots+settles a fresh Bus/CPU pair on `rom`, the same two-stage process
// (run to first halted(), then a further settle window) basic_load_
// roundtrip_test.cpp's own bootAndSettle() uses and documents at length --
// see that file for why the first halted() alone isn't the real settled
// state.
struct BootedMachine {
  pc1500::Keyboard keyboard;
  pc1500::Bus bus{keyboard};
  lh5801::CPU cpu{bus};
  int cyclesSinceTimerTick = 0;
};

void stepOne(BootedMachine& m) {
  int c = m.cpu.step();
  int used = (c > 0) ? c : 1;
  m.cyclesSinceTimerTick += used;
  m.bus.advanceCycles(used);
  while (m.cyclesSinceTimerTick >= kCyclesPerTimerTick) {
    m.cpu.tickTimer();
    m.cyclesSinceTimerTick -= kCyclesPerTimerTick;
  }
}

// extRam0000Bytes/extRamExtBytes/variant set the machine's RAM. The default
// is the 26K the expansion module itself adds (16K at 0000H, 10K at 4800H):
// every test here is of that module, so none runs on a bare machine. They
// must be set before cpu.reset() so BASIC's own boot-time RAM scan sees
// them, matching AppConfig::isPC1500A/extRamExtBytes's own documented
// ordering requirement (src/hoststate/app_config.h).
std::unique_ptr<BootedMachine> bootAndSettle(
    const std::vector<uint8_t>& rom, size_t extRam0000Bytes = 0x4000, size_t extRamExtBytes = 0x2800,
    pc1500::Bus::MachineVariant variant = pc1500::Bus::MachineVariant::PC1500, bool internalCard = false) {
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  // Variant first -- extRamExtBytes is interpreted relative to whichever
  // variant is current (Bus::extRamExtBase()), same ordering the real
  // main.cpp's own pre-reset block uses.
  m->bus.setMachineVariant(variant);
  m->bus.setExtRam0000Size(extRam0000Bytes);
  m->bus.setExtRamExtSize(extRamExtBytes);
  if (internalCard) m->bus.setInternalCard(true);  // the card's banks in place of 16K
  m->cpu.reset();
  long bootCycles = 0;
  constexpr long kMaxBootCycles = 20'000'000;
  while (!m->cpu.halted() && bootCycles < kMaxBootCycles) {
    stepOne(*m);
    bootCycles++;
  }
  constexpr long kPostBootSettleCycles = 4'000'000;
  for (long i = 0; i < kPostBootSettleCycles; i++) stepOne(*m);
  return m;
}

// Loads the built expansion ROM at the same address/window layout the real
// firmware uses (base=8800, 2K data window 8000-87FF, instruction byte at
// 87FF -- moved from base=9000/4K data window 2026-08-18 to grow the ROM
// region to 6K; unrelated to bus_test.cpp's own makeExpansionBus(), which
// tests the generic loadExpansionModule mechanism against a synthetic
// hand-built ROM at a still-arbitrary 0x9000, not this real one), then
// points its ExpansionMock at a real host directory.
void loadExpansionRom(BootedMachine& m, const std::vector<uint8_t>& expRom, const fs::path& sdDir) {
  m.bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF);
  m.bus.expansionMock().setRootDir(sdDir);
}

void runKeyAction(BootedMachine& m, pc1500::Key key, bool pressed, int framesToWait) {
  m.bus.setKeyState(key, pressed);
  for (int f = 0; f < framesToWait; f++)
    for (int i = 0; i < kCyclesPerFrame; i++) stepOne(m);
}

// A single tap+release of a dedicated key (CL, Enter, cursor keys, etc.) --
// not routed through charToTapActions, which only maps printable
// characters, matching testBreakStopsRunningProgram's own Key::Mode usage.
void tapKey(BootedMachine& m, pc1500::Key key) {
  runKeyAction(m, key, true, pc1500::basic::kTapFrames);
  runKeyAction(m, key, false, pc1500::basic::kIdleFrames);
}

// Types `text` character-by-character via charToTapActions -- the same
// primitive the live host's interactive `type` FIFO command and
// typeBasicProgramText both build on -- deliberately *not*
// typeBasicProgramText itself, since that function drives BASIC's PRO-mode
// *program-line* editor (line numbers, multi-pass long lines) and SDLS/MEM/
// NEW0 are direct, immediate-mode commands typed straight at the READY
// prompt, a different context entirely.
void typeText(BootedMachine& m, const std::string& text) {
  for (char c : text) {
    std::deque<pc1500::basic::QueuedKeyAction> actions;
    if (!pc1500::basic::charToTapActions(c, &actions)) continue;
    for (const auto& a : actions) runKeyAction(m, a.key, a.pressed, a.framesToWait);
  }
}

// Bounded wait for the CPU to settle at the idle address (see kIdleAddr's
// own comment) -- the in-process equivalent of the live-testing convention
// of sleeping a guessed number of milliseconds after each keypress, except
// deterministic: it returns as soon as the real condition is true rather
// than hoping a fixed delay was long enough.
// With the external keyboard's driver on (79D4H = 55H), the machine idles
// at the same place in the driver's copy of the loop (KBD_LOOP, from the
// module ROM's descriptor at 8811H) instead.
bool waitForIdle(BootedMachine& m, long maxInstructions = 2'000'000) {
  uint16_t driverIdle = kIdleAddr;
  if (m.bus.readME0(0x79D4) == 0x55) {
    uint16_t loop = static_cast<uint16_t>(m.bus.readME0(0x8811) << 8 | m.bus.readME0(0x8812));
    driverIdle = static_cast<uint16_t>(loop + (kIdleAddr - 0xE24A));
  }
  for (long i = 0; i < maxInstructions; i++) {
    if ((m.cpu.p() == kIdleAddr || m.cpu.p() == driverIdle) && m.cpu.halted()) return true;
    stepOne(m);
  }
  return false;
}

// The exact regression reported live: run SDLS, browse (no navigation
// needed to reproduce this), press Enter to exit, then start typing a
// fresh command. Before this fix, KEYWORD_RETURN redraws ">" directly to
// VRAM (a purely cosmetic fix) but never resets whatever field the real
// line editor uses to track "how many characters are in the current input
// line" -- so it's still logically midway through the old "SDLS" line, and
// new characters get appended onto it instead of starting fresh. Checked
// *during* typing "MEM", before Enter is pressed for it -- that's exactly
// where the user observed the tokenized line "SDLS MEM" on screen.
void testSlsExitThenTypingDoesNotConcatenate() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf(
        "SKIP: testSlsExitThenTypingDoesNotConcatenate -- ROM1.BIN and/or "
        "rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sls_concat");
  {
    std::ofstream f(sdDir / "TEST.BAS", std::ios::binary);
    f << "10 PRINT 1\n";
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLS");
  tapKey(*m, pc1500::Key::Ent);  // dispatch SDLS
  CHECK(waitForIdle(*m));        // settles on SDLS's own KEYSCAN_WAIT loop

  tapKey(*m, pc1500::Key::Ent);  // the "exit" Enter
  CHECK(waitForIdle(*m));

  typeText(*m, "MEM");
  std::string beforeEnter = readDisplayBuffer(m->bus);
  CHECK(beforeEnter == "MEM");
  if (beforeEnter != "MEM") {
    std::printf("  DISP_BUFFER after typing \"MEM\" post-SDLS-exit: \"%s\" (want \"MEM\")\n",
                beforeEnter.c_str());
  }
}

// SDLS's directory listing must not show BASIC's own blinking block
// cursor. Root cause: DISP_N_CHARS0 (ROM1.BIN's shared display routine,
// which SD_LIST_DISPLAY calls to blit each entry) has a side effect of
// moving BLINK_CURSOR_H/L (787EH/787FH) to point right after whatever it
// just drew -- correct for its real purpose (echoing typed input) but
// wrong for a non-interactive listing. Confirmed live this left a visible
// blinking block mid-line; fixed by SD_LIST_DISPLAY resetting
// BLINK_CURSOR_H/L back to 7400H (confirmed live to be exactly what a
// genuinely idle prompt holds there) right after its own DISP_N_CHARS0
// call. Checked after both the initial draw and a Down-arrow redraw,
// since SD_LIST_UP/DOWN redraw via the same shared SD_LIST_DISPLAY.
void testSdlsHidesBlinkingCursorDuringBrowse() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf(
        "SKIP: testSdlsHidesBlinkingCursorDuringBrowse -- ROM1.BIN and/or "
        "rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sls_cursor");
  {
    std::ofstream f(sdDir / "TEST.BAS", std::ios::binary);
    f << "10 PRINT 1\n";
  }
  {
    std::ofstream f(sdDir / "OTHER.BAS", std::ios::binary);
    f << "\xF0\x97\xF6\x32\x0D\xFF";
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLS");
  tapKey(*m, pc1500::Key::Ent);  // dispatch -- draws the first entry
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(0x787E) == 0x74);
  CHECK(m->bus.readME0(0x787F) == 0x00);

  tapKey(*m, pc1500::Key::Down);  // redraws via the same SD_LIST_DISPLAY
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(0x787E) == 0x74);
  CHECK(m->bus.readME0(0x787F) == 0x00);
}

// Real-hardware bug (2026-09-19/20): scrolling down through a listing was
// fine, but scrolling back up sometimes showed a corrupted file name --
// "random and less repeatable" than the separate summary-line "r" bug.
// Root cause: SD_LIST_INDEX_ABS/COUNT_ABS/ADDR_HI_ABS/ADDR_LO_ABS (the
// browser's own navigation state, rewritten on every Up/Down keypress)
// used to live at EXP_SCRATCH_ABS (window offset 256) -- which a real
// directory entry's own data reaches once there are 9+ files: entry #8
// occupies window offsets [242, 272), which contains [256, 260), so
// every Up/Down write silently clobbered the last 2 characters of entry
// #8's name and the first 2 of its size text with whatever navigation
// state was current at that moment. Invisible while scrolling past it
// (not being displayed at that instant); only visible the next time it's
// redrawn -- which is why going back up to revisit it looked like random
// corruption, when it was really just stale index/address bytes. Fixed
// by moving that state to a dedicated SD_LIST_SCRATCH_ABS (window offset
// 2038) past every entry's and the summary line's maximum reach. This
// test needs 9+ files specifically to reach entry #8 and would have
// failed before that fix (entry #8's name changing between the first
// visit and a later revisit after scrolling further and back).
void testSdlsScrollUpDoesNotCorruptEntryPastScratchOffset() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf(
        "SKIP: testSdlsScrollUpDoesNotCorruptEntryPastScratchOffset -- ROM1.BIN "
        "and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sls_scratch_collision");
  for (int i = 0; i < 12; i++) {
    std::ofstream f(sdDir / ("FILE" + std::to_string(i) + ".BAS"), std::ios::binary);
    f << "10 PRINT 1\n";
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLS");
  tapKey(*m, pc1500::Key::Ent);  // dispatch -- draws entry 0
  CHECK(waitForIdle(*m));

  for (int i = 0; i < 8; i++) {  // walk down to entry #8 (0-indexed)
    tapKey(*m, pc1500::Key::Down);
    CHECK(waitForIdle(*m));
  }
  std::string entry8Before = readDisplayBuffer(m->bus);

  for (int i = 0; i < 3; i++) {  // scroll further down (entries 9-11)...
    tapKey(*m, pc1500::Key::Down);
    CHECK(waitForIdle(*m));
  }
  for (int i = 0; i < 3; i++) {  // ...and back up to entry #8 again
    tapKey(*m, pc1500::Key::Up);
    CHECK(waitForIdle(*m));
  }
  std::string entry8After = readDisplayBuffer(m->bus);

  CHECK(entry8Before == entry8After);
  if (entry8Before != entry8After) {
    std::printf("  entry #8 before further scrolling: \"%s\"\n", entry8Before.c_str());
    std::printf("  entry #8 after scrolling down and back up:  \"%s\"\n", entry8After.c_str());
  }
}

// SDMKDIR "<name>" creates a real subdirectory under the SD root.
void testSdmkdirCreatesDirectory() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdmkdirCreatesDirectory -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdmkdir");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDMKDIR \"NEWDIR\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(fs::is_directory(sdDir / "NEWDIR"));
}

// SDRMDIR "<name>" removes an empty subdirectory.
void testSdrmdirRemovesEmptyDirectory() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdrmdirRemovesEmptyDirectory -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdrmdir");
  fs::create_directory(sdDir / "EMPTYDIR");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDRMDIR \"EMPTYDIR\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(!fs::exists(sdDir / "EMPTYDIR"));
}

// Two edge cases tested directly against ExpansionMock's own
// processCommand, bypassing the full ROM dispatch: SDCD_ROUTINE/
// SDMKDIR_ROUTINE/SDRMDIR_ROUTINE don't distinguish EXP_STATUS_SUCCESS
// from EXP_STATUS_ERROR at all (silent abort either way -- see their own
// block comment in rom.asm), so the actual behavior under test here --
// does the mock's own status byte come back right -- isn't observable
// through a full keystroke-driven test. No ROM/boot needed at all since
// processCommand is called directly.

// SDMKDIR on a name that already exists as a directory must fail, not
// silently no-op as success -- std::filesystem::create_directory itself
// returns false (not newly created) without setting an error_code in
// this exact case, so this specifically confirms
// ExpansionMock::makeSdDir's own `created && !ec` check correctly turns
// that "false, no error" combination into EXP_STATUS_ERROR rather than
// treating the lack of an error_code as success.
void testSdmkdirFailsIfDirectoryAlreadyExists() {
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdmkdir_exists");
  fs::create_directory(sdDir / "EXISTING");

  pc1500::Keyboard kb;
  pc1500::Bus bus(kb);
  bus.expansionMock().setRootDir(sdDir);

  std::vector<uint8_t> window(4096, 0xFF);
  const std::string name = "EXISTING";
  window[0] = 0;
  window[1] = static_cast<uint8_t>(name.size());
  for (size_t i = 0; i < name.size(); i++) window[2 + i] = static_cast<uint8_t>(name[i]);

  bus.expansionMock().processCommand(pc1500::ExpansionMock::kCommandMakeSdDir, window, 0x7FF);
  bus.expansionMock().waitUntilIdleForTest();
  CHECK(bus.expansionMock().pollStatus() == pc1500::ExpansionMock::kStatusError);
}

// SDRMDIR on a non-empty directory must fail and leave it (and its
// contents) completely untouched -- matches real emFile's own FS_RmDir
// semantics (fails outright, never recurses).
void testSdrmdirFailsOnNonEmptyDirectory() {
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdrmdir_nonempty");
  fs::create_directory(sdDir / "NONEMPTY");
  {
    std::ofstream f(sdDir / "NONEMPTY" / "FILE.TXT", std::ios::binary);
    f << "x";
  }

  pc1500::Keyboard kb;
  pc1500::Bus bus(kb);
  bus.expansionMock().setRootDir(sdDir);

  std::vector<uint8_t> window(4096, 0xFF);
  const std::string name = "NONEMPTY";
  window[0] = 0;
  window[1] = static_cast<uint8_t>(name.size());
  for (size_t i = 0; i < name.size(); i++) window[2 + i] = static_cast<uint8_t>(name[i]);

  bus.expansionMock().processCommand(pc1500::ExpansionMock::kCommandRemoveSdDir, window, 0x7FF);
  bus.expansionMock().waitUntilIdleForTest();
  CHECK(bus.expansionMock().pollStatus() == pc1500::ExpansionMock::kStatusError);
  CHECK(fs::exists(sdDir / "NONEMPTY"));
  CHECK(fs::exists(sdDir / "NONEMPTY" / "FILE.TXT"));
}

// SDCD "<name>" changes the directory subsequent SD commands (SDLOAD here)
// resolve names against -- the actual end-to-end point of having a
// current-directory concept at all, not just that ExpansionMock's own
// currentDir_ field changes. A same-named file sits both at the root and
// inside the subdirectory, with different contents, so loading it after
// SDCD proves the *subdirectory's* copy was the one actually read.
void testSdcdAffectsSubsequentFileCommands() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcdAffectsSubsequentFileCommands -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcd");
  fs::create_directory(sdDir / "SUBDIR");
  // "10 PRINT 1" / "20 END", tokenized -- the same fixture bytes used
  // elsewhere this session, sitting at the SD root.
  const std::vector<uint8_t> kRootFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D,
                                              0x00, 0x14, 0x03, 0xF1, 0x8E, 0x0D, 0xFF};
  // "10 END" tokenized -- deliberately different content, same filename,
  // inside SUBDIR.
  const std::vector<uint8_t> kSubdirFixture = {0x00, 0x0A, 0x03, 0xF1, 0x8E, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "TEST.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kRootFixture.data()),
            static_cast<std::streamsize>(kRootFixture.size()));
  }
  {
    std::ofstream f(sdDir / "SUBDIR" / "TEST.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kSubdirFixture.data()),
            static_cast<std::streamsize>(kSubdirFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"SUBDIR\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.expansionMock().currentDir() == sdDir / "SUBDIR");

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD \"TEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::string readError;
  std::vector<uint8_t> loadedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  CHECK(loadedProgram == kSubdirFixture);  // SUBDIR's own copy, not the root's
  if (loadedProgram != kSubdirFixture) {
    std::printf("  loadedProgram.size()=%zu (expected SUBDIR's %zu-byte fixture)\n",
                loadedProgram.size(), kSubdirFixture.size());
  }
}

// SDPWD triggers GET_SD_CWD and stages its length-prefixed response at
// EXP_SCRATCH_ABS (787EH.. wait -- 8100H, see rom_defs.inc's own
// EXP_SCRATCH_ABS) for SD_LIST_DISPLAY's shared DISP_N_CHARS0 blit to draw.
// Checked by reading that staged response directly rather than decoding
// rendered VRAM pixels -- the actual new logic under test is "did SDPWD
// trigger the right command and stage the right bytes", not DISP_N_CHARS0's
// own already-proven rendering.
void testSdpwdStagesCurrentDirectoryResponse() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf(
        "SKIP: testSdpwdStagesCurrentDirectoryResponse -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdpwd");
  fs::create_directory(sdDir / "SUBDIR");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  // Before any SDCD at all, SDPWD must report exactly "/" -- the SD root,
  // not emFile's own root representation (which may not even be "/").
  constexpr uint16_t kExpScratchAbsRoot = 0x8100;
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDPWD");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  {
    uint8_t rootLen = m->bus.readME0(kExpScratchAbsRoot);
    std::string rootCwd;
    for (uint8_t i = 0; i < rootLen; i++) {
      rootCwd += static_cast<char>(m->bus.readME0(kExpScratchAbsRoot + 1 + i));
    }
    CHECK(rootCwd == "/");
    if (rootCwd != "/") std::printf("  SDPWD at root staged \"%s\" (want \"/\")\n", rootCwd.c_str());
  }

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"SUBDIR\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDPWD");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  constexpr uint16_t kExpScratchAbs = 0x8100;
  uint8_t len = m->bus.readME0(kExpScratchAbs);
  std::string cwd;
  for (uint8_t i = 0; i < len; i++) cwd += static_cast<char>(m->bus.readME0(kExpScratchAbs + 1 + i));
  CHECK(cwd == "/SUBDIR");
  if (cwd != "/SUBDIR") {
    std::printf("  SDPWD staged \"%s\" (want \"/SUBDIR\")\n", cwd.c_str());
  }
}

// SDLS's listing must include subdirectories alongside files, with
// "<DIR>" (right-justified, same column real sizes occupy) instead of a
// size -- checked by reading the raw EXP_COMMAND_LIST_SD_DIR wire format
// directly (EXP_BUFFER_START_ABS=0x8000: 2-byte BE count, then
// kDirRecordSize=30-byte records: 16 bytes name, 10 bytes size text, 4
// bytes binary size) rather than decoding rendered VRAM -- SD_LIST_DISPLAY
// itself is already well-tested elsewhere (SDLS/SDLOAD browsing), so the
// new thing actually under test here is main.c's/ExpansionMock's own
// listing content, not the ROM's shared blit primitive. Also confirms
// SDLS respects a prior SDCD (a real gap found and fixed alongside this
// same change -- ExpansionMock::listSdDir used to always list the root).
void testSdlsListsDirectoriesWithDirMarker() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdlsListsDirectoriesWithDirMarker -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdls_dirs");
  fs::create_directory(sdDir / "ADIR");
  {
    std::ofstream f(sdDir / "AFILE.BAS", std::ios::binary);
    f << "10 END\n";
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLS");
  tapKey(*m, pc1500::Key::Ent);  // dispatch -- triggers LIST_SD_DIR, draws the first entry
  CHECK(waitForIdle(*m));

  constexpr uint16_t kBufAbs = 0x8000;
  constexpr int kNameLen = 16;
  constexpr int kSizeTextLen = 10;
  constexpr int kRecordSize = 30;
  uint16_t count = (static_cast<uint16_t>(m->bus.readME0(kBufAbs)) << 8) | m->bus.readME0(kBufAbs + 1);
  CHECK(count == 2);  // ADIR + AFILE.BAS

  bool foundDir = false, foundFile = false;
  for (uint16_t i = 0; i < count; i++) {
    uint16_t entryOff = kBufAbs + 2 + i * kRecordSize;
    std::string name, sizeText;
    for (int j = 0; j < kNameLen; j++) name += static_cast<char>(m->bus.readME0(entryOff + j));
    for (int j = 0; j < kSizeTextLen; j++) {
      sizeText += static_cast<char>(m->bus.readME0(entryOff + kNameLen + j));
    }
    // Trim trailing spaces off the space-padded name field for a clean comparison.
    while (!name.empty() && name.back() == ' ') name.pop_back();
    if (name == "ADIR") {
      foundDir = true;
      CHECK(sizeText == "     <DIR>");  // right-justified in the 10-byte field
      if (sizeText != "     <DIR>") std::printf("  ADIR size text: \"%s\"\n", sizeText.c_str());
    } else if (name == "AFILE.BAS") {
      foundFile = true;
      CHECK(sizeText.find("<DIR>") == std::string::npos);  // a real file, not marked as a directory
    }
  }
  CHECK(foundDir);
  CHECK(foundFile);
}

// SDCD/SDMKDIR/SDRMDIR all require a "<name>" argument -- missing it must
// raise a genuine BASIC ERROR 1, matching SDSAVE's own established
// convention for a deliberate operation with a malformed/missing argument
// (as opposed to SDLOAD's own silent-abort-on-malformed-argument, a
// passive browsing command).
void testSdDirectoryCommandsRaiseError1WithoutArgument() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf(
        "SKIP: testSdDirectoryCommandsRaiseError1WithoutArgument -- ROM1.BIN and/or "
        "rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sddir_error1");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  for (const char* cmd : {"SDCD", "SDMKDIR", "SDRMDIR"}) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "NEW0");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));

    // Reset ERL to a sentinel neither 0 nor 1 before each attempt -- NEW0
    // doesn't touch it, so without this a stale ERL==1 from a *previous*
    // iteration would make a genuinely-broken later command falsely pass.
    m->bus.writeME0(kErlAbs, 0xEE);

    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, cmd);  // no argument at all
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));

    CHECK(m->bus.readME0(kErlAbs) == 1);
    if (m->bus.readME0(kErlAbs) != 1) {
      std::printf("  %s with no argument: ERL=%u (want 1)\n", cmd, m->bus.readME0(kErlAbs));
    }
  }
}

// Separate, previously-documented bug (see the KNOWN SEPARATE BUG comment
// block that used to sit in rom.asm right after KEYWORD_RETURN): a third
// Enter, pressed on the idle prompt with nothing typed after exiting SDLS,
// could silently re-dispatch SDLS_ROUTINE from scratch -- confirmed live by
// watching EXP_BUFFER get overwritten with a brand new LIST_SD_DIR round
// trip. Checked here by planting a sentinel in the data window's count
// field right after SDLS's real exit, then confirming a stray extra Enter
// doesn't touch it -- if SDLS got re-dispatched, ExpansionMock would
// overwrite this with a fresh (correct) count, silently masking the bug.
void testStrayEnterAfterSlsExitDoesNotRedispatch() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf(
        "SKIP: testStrayEnterAfterSlsExitDoesNotRedispatch -- ROM1.BIN and/or "
        "rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sls_redispatch");
  {
    std::ofstream f(sdDir / "TEST.BAS", std::ios::binary);
    f << "10 PRINT 1\n";
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLS");
  tapKey(*m, pc1500::Key::Ent);  // dispatch
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Ent);  // real exit
  CHECK(waitForIdle(*m));

  constexpr uint16_t kExpBufferStart = 0x8000;
  m->bus.writeME0(kExpBufferStart, 0xAA);
  m->bus.writeME0(kExpBufferStart + 1, 0x55);

  tapKey(*m, pc1500::Key::Ent);  // the stray, unrelated third Enter
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kExpBufferStart) == 0xAA);
  CHECK(m->bus.readME0(kExpBufferStart + 1) == 0x55);
  if (m->bus.readME0(kExpBufferStart) != 0xAA || m->bus.readME0(kExpBufferStart + 1) != 0x55) {
    std::printf("  EXP_BUFFER count field changed after a stray Enter -- SDLS got re-dispatched\n");
  }
}

// SDLOAD's no-argument form: browse the same listing SDLS uses, but L
// selects-and-loads the highlighted file instead of exiting, Enter is
// ignored, and only CL/BREAK abort. The fixture file is generated on the
// fly via saveBasicProgram -- SDLOAD expects the same raw-tokenized-bytes
// format that function (and readBasicProgramBytes, used below to verify)
// produce/consume, per SDLOAD_ROUTINE's own header comment in rom.asm.
// Pressing Enter before L implicitly verifies Enter is really ignored (not
// an abort key here): if it had aborted, the subsequent L would just be
// ordinary typed text at the READY prompt, nothing would load, and the
// final byte-for-byte comparison below would fail.
void testSdloadSelectsAndLoadsFile() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf(
        "SKIP: testSdloadSelectsAndLoadsFile -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload");
  fs::path fixturePath = sdDir / "TEST.BAS";
  {
    auto fixtureMachine = bootAndSettle(rom);
    std::string loadError;
    bool loaded = pc1500::basic::typeBasicProgramText(fixtureMachine->bus, fixtureMachine->cpu,
                                                        "10 PRINT 1\n20 END\n", kCyclesPerFrame,
                                                        kCyclesPerTimerTick, &loadError);
    CHECK(loaded);
    if (!loaded) {
      std::printf("  fixture generation loadError: %s\n", loadError.c_str());
      return;
    }
    std::string saveError;
    CHECK(pc1500::basic::saveBasicProgram(fixtureMachine->bus, fixturePath.string().c_str(),
                                           &saveError));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD");
  tapKey(*m, pc1500::Key::Ent);  // dispatch -- shows the file browser
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Ent);  // must be ignored, not select or abort
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::L);  // select the (only) listed file and load it
  CHECK(waitForIdle(*m));

  std::string readError;
  std::vector<uint8_t> loadedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  std::vector<uint8_t> fixtureBytes = readFile(fixturePath.string());
  CHECK(!loadedProgram.empty());
  CHECK(!fixtureBytes.empty());
  CHECK(loadedProgram == fixtureBytes);
  if (loadedProgram != fixtureBytes) {
    std::printf("  loadedProgram.size()=%zu fixtureBytes.size()=%zu\n", loadedProgram.size(),
                fixtureBytes.size());
  }

  std::string detok;
  std::string detokError;
  CHECK(pc1500::basic::detokenizeBasicProgram(loadedProgram, &detok, &detokError));
  CHECK(detok.find("PRINT") != std::string::npos);
}

// Writes an M-mode fixture file: a 4-byte big-endian header (target
// address, then call address -- 0x0000 = "don't call anything") followed
// immediately by the raw payload bytes -- no length field, read-to-EOF,
// matching the format documented in SDLOAD_ROUTINE's header comment and
// written by SDSAVE M itself.
void writeMFixture(const fs::path& path, uint16_t headerAddr, const std::vector<uint8_t>& payload,
                    uint16_t callAddr = 0x0000) {
  std::ofstream f(path, std::ios::binary);
  f.put(static_cast<char>(headerAddr >> 8));
  f.put(static_cast<char>(headerAddr & 0xFF));
  f.put(static_cast<char>(callAddr >> 8));
  f.put(static_cast<char>(callAddr & 0xFF));
  f.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
}

bool payloadMatches(pc1500::Bus& bus, uint16_t addr, const std::vector<uint8_t>& payload) {
  for (size_t i = 0; i < payload.size(); i++) {
    if (bus.readME0(static_cast<uint16_t>(addr + i)) != payload[i]) return false;
  }
  return true;
}

// SDLOAD "<filename>" (BASIC mode, quoted-filename argument): loads the
// named file directly, with no browse listing and no L keypress -- the
// second of the two direct-argument forms SDLOAD_ROUTINE's SDLOAD_ARG_
// FILENAME_BASIC branch implements. Confirms the quoted-name argument
// parser (SD_PARSE_QUOTED_NAME) correctly reads the raw DISP_BUFFER text
// typed after SDLOAD, and that typing '"' via charToTapActions (which maps
// it to Shift+F2, not a QWERTY Shift+2) round-trips correctly.
void testSdloadDirectFilenameLoad() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadDirectFilenameLoad -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_direct_filename");
  fs::path fixturePath = sdDir / "TEST.BAS";
  {
    auto fixtureMachine = bootAndSettle(rom);
    std::string loadError;
    bool loaded = pc1500::basic::typeBasicProgramText(fixtureMachine->bus, fixtureMachine->cpu,
                                                        "10 PRINT 1\n20 END\n", kCyclesPerFrame,
                                                        kCyclesPerTimerTick, &loadError);
    CHECK(loaded);
    if (!loaded) {
      std::printf("  fixture generation loadError: %s\n", loadError.c_str());
      return;
    }
    std::string saveError;
    CHECK(pc1500::basic::saveBasicProgram(fixtureMachine->bus, fixturePath.string().c_str(),
                                           &saveError));
  }
  // A second, unrelated file in the directory proves this really is a
  // direct load and not an accidental browse-and-select-first-entry.
  {
    std::ofstream f(sdDir / "OTHER.BAS", std::ios::binary);
    f << "\xF0\x97\xF6\x32\x0D\xFF";
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  // Deliberately typed with the natural space after SDLOAD (not
  // concatenated) -- SDLOAD_ROUTINE must skip it before checking the
  // argument's first character; catches a real bug found live where a
  // typed space made every SDLOAD M/filename form fall through to abort.
  typeText(*m, "SDLOAD \"TEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);  // dispatch -- should load immediately, no browser
  CHECK(waitForIdle(*m));

  // Stack-balance regression check: SD_OPEN_AND_LOAD used to be reached via
  // `sjp` (pushing a return address) but only ever exits via `jmp
  // KEYWORD_RETURN`, never `rtn` -- a permanent 2-byte-per-call stack leak
  // that a live session's own S=0x784B (not the documented clean-idle
  // baseline 0x784D) caught. Fixed by calling it via `jmp` instead (it
  // never returns to its caller anyway); this check guards against that
  // regressing.
  CHECK(m->cpu.s() == 0x784D);
  std::string readError;
  std::vector<uint8_t> loadedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  std::vector<uint8_t> fixtureBytes = readFile(fixturePath.string());
  CHECK(!loadedProgram.empty());
  CHECK(loadedProgram == fixtureBytes);
  if (loadedProgram != fixtureBytes) {
    std::printf("  loadedProgram.size()=%zu fixtureBytes.size()=%zu\n", loadedProgram.size(),
                fixtureBytes.size());
  }
}

// SDLOAD M with no filename: brings up the same browse listing as bare
// SDLOAD, but L-selecting a file loads it as binary data to the address
// embedded in the file's own 2-byte header (SDLOAD_MODE_M_HEADER), not into
// the BASIC program area.
void testSdloadMHeaderBrowseSelectsFile() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadMHeaderBrowseSelectsFile -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_m_browse");
  constexpr uint16_t kHeaderAddr = 0x4400;
  const std::vector<uint8_t> kPayload = {0x11, 0x22, 0x33, 0x44, 0x55};
  writeMFixture(sdDir / "BIN1.BIN", kHeaderAddr, kPayload);

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD M");  // natural space -- see testSdloadDirectFilenameLoad's comment
  tapKey(*m, pc1500::Key::Ent);  // dispatch -- shows the file browser
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::L);  // select the (only) listed file and load it
  CHECK(waitForIdle(*m));

  CHECK(payloadMatches(m->bus, kHeaderAddr, kPayload));
}

// SDLOAD M "<filename>" (no comma/address argument): direct load, no
// browser, target address comes from the file's own header.
void testSdloadMDirectHeaderAddress() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadMDirectHeaderAddress -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_m_direct_header");
  constexpr uint16_t kHeaderAddr = 0x4410;
  const std::vector<uint8_t> kPayload = {0xAA, 0xBB, 0xCC};
  writeMFixture(sdDir / "BIN1.BIN", kHeaderAddr, kPayload);

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD M \"BIN1.BIN\"");
  tapKey(*m, pc1500::Key::Ent);  // dispatch -- direct load, no browser
  CHECK(waitForIdle(*m));

  CHECK(m->cpu.s() == 0x784D);  // stack-balance regression check, see testSdloadDirectFilenameLoad
  CHECK(payloadMatches(m->bus, kHeaderAddr, kPayload));
}

// SDLOAD M "<filename>",<address> -- relocated load, address given in
// decimal. The file's own header address (deliberately different from the
// relocation target here) must be ignored.
void testSdloadMExplicitAddressDecimal() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadMExplicitAddressDecimal -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_m_explicit_decimal");
  constexpr uint16_t kHeaderAddr = 0x0000;   // deliberately wrong -- must be ignored
  constexpr uint16_t kTargetAddr = 0x4420;   // 17440 decimal
  const std::vector<uint8_t> kPayload = {0x01, 0x02, 0x03, 0x04};
  writeMFixture(sdDir / "BIN1.BIN", kHeaderAddr, kPayload);

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD M \"BIN1.BIN\"," + std::to_string(kTargetAddr));
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(payloadMatches(m->bus, kTargetAddr, kPayload));
  CHECK(!payloadMatches(m->bus, kHeaderAddr, kPayload));  // proves relocation actually happened
}

// SDLOAD M "<filename>",&<address> -- relocated load, address given in hex
// (the '&' prefix, matching PEEK/POKE's own convention).
void testSdloadMExplicitAddressHex() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadMExplicitAddressHex -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_m_explicit_hex");
  constexpr uint16_t kHeaderAddr = 0x0000;  // deliberately wrong -- must be ignored
  constexpr uint16_t kTargetAddr = 0x4430;
  const std::vector<uint8_t> kPayload = {0x9A, 0x9B, 0x9C};
  writeMFixture(sdDir / "BIN1.BIN", kHeaderAddr, kPayload);

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD M \"BIN1.BIN\",&4430");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(payloadMatches(m->bus, kTargetAddr, kPayload));
  CHECK(!payloadMatches(m->bus, kHeaderAddr, kPayload));
}

// SDSAVE "<filename>" (BASIC mode, new file, no existing file to prompt
// about): saves the current program, then a fresh SDLOAD "<filename>"
// round-trips it back byte-for-byte -- the same style of round-trip
// testSdloadSelectsAndLoadsFile already uses, but exercising SDSAVE's own
// write path instead of a host-generated fixture.
void testSdsaveBasicRoundTrip() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdsaveBasicRoundTrip -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdsave_basic_roundtrip");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::string loadError;
  bool loaded = pc1500::basic::typeBasicProgramText(m->bus, m->cpu, "10 PRINT 1\n20 END\n",
                                                      kCyclesPerFrame, kCyclesPerTimerTick, &loadError);
  CHECK(loaded);
  if (!loaded) {
    std::printf("  fixture generation loadError: %s\n", loadError.c_str());
    return;
  }
  std::string readError;
  std::vector<uint8_t> savedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  CHECK(!savedProgram.empty());

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE \"OUT.BAS\"");
  tapKey(*m, pc1500::Key::Ent);  // new file -- no overwrite prompt expected
  CHECK(waitForIdle(*m));

  std::vector<uint8_t> onDisk = readFile((sdDir / "OUT.BAS").string());
  CHECK(ce158Program(onDisk) == savedProgram);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD \"OUT.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::vector<uint8_t> reloaded = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  CHECK(reloaded == savedProgram);
}

// SDSAVE/SDLOAD round trip with a fixture large enough (>2048 bytes,
// spanning at least 3 widened 1024-byte chunks) to prove the widened
// EXP_MAX_TRANSFER_LEN chunking/chaining actually works across chunk
// boundaries, not just for a single-chunk fixture like
// testSdsaveBasicRoundTrip.
void testSdsaveSdloadWidenedChunkRoundTrip() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdsaveSdloadWidenedChunkRoundTrip -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  // Build a BASIC program comfortably over 2048 bytes of tokenized program
  // text so a save/load round trip must cross at least two 1024-byte
  // chunk boundaries in both SD_WRITE_RANGE and SD_OPEN_AND_LOAD_READ_LOOP.
  std::string programText;
  for (int i = 0; i < 120; ++i) {
    programText += std::to_string(10 + i * 10);
    programText += " REM AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n";
  }
  programText += "9999 END\n";

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdsave_widened_chunk_roundtrip");
  // Default (unexpanded) program RAM is too small to hold a >2048-byte
  // fixture -- give the machine extension RAM (as testSdmVariables and
  // others already do for oversized fixtures) so the fixture itself, not
  // an unrelated RAM ceiling, is what's under test here.
  auto m = bootAndSettle(rom, /*extRam0000Bytes=*/16384);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::string loadError;
  bool loaded = pc1500::basic::typeBasicProgramText(m->bus, m->cpu, programText, kCyclesPerFrame,
                                                      kCyclesPerTimerTick, &loadError);
  CHECK(loaded);
  if (!loaded) {
    std::printf("  fixture generation loadError: %s\n", loadError.c_str());
    return;
  }
  std::string readError;
  std::vector<uint8_t> savedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  CHECK(!savedProgram.empty());
  CHECK(savedProgram.size() > 2048);
  if (savedProgram.size() <= 2048) {
    std::printf("  fixture too small: %zu bytes (need > 2048 to force multiple chunks)\n",
                savedProgram.size());
  }

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE \"BIG.BAS\"");
  tapKey(*m, pc1500::Key::Ent);  // new file -- no overwrite prompt expected
  CHECK(waitForIdle(*m));

  std::vector<uint8_t> onDisk = readFile((sdDir / "BIG.BAS").string());
  CHECK(ce158Program(onDisk) == savedProgram);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD \"BIG.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::vector<uint8_t> reloaded = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  CHECK(reloaded == savedProgram);
}

// SDSAVE onto a filename that already exists: pressing anything but Y at
// the confirmation prompt must leave the existing file completely
// untouched.
void testSdsaveOverwritePromptNAborts() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdsaveOverwritePromptNAborts -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdsave_overwrite_abort");
  fs::path targetPath = sdDir / "OUT.BAS";
  const std::vector<uint8_t> kOriginal = {0xAA, 0xBB, 0xCC, 0xFF};
  {
    std::ofstream f(targetPath, std::ios::binary);
    f.write(reinterpret_cast<const char*>(kOriginal.data()),
            static_cast<std::streamsize>(kOriginal.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE \"OUT.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));  // blocked on the confirmation prompt's own KEYSCAN_WAIT

  tapKey(*m, pc1500::Key::Cl);  // anything but Y -- must abort
  CHECK(waitForIdle(*m));

  std::vector<uint8_t> onDisk = readFile(targetPath.string());
  CHECK(onDisk == kOriginal);
}

// Same setup as above, but pressing Y confirms the overwrite.
void testSdsaveOverwritePromptYOverwrites() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdsaveOverwritePromptYOverwrites -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdsave_overwrite_confirm");
  fs::path targetPath = sdDir / "OUT.BAS";
  const std::vector<uint8_t> kOriginal = {0xAA, 0xBB, 0xCC, 0xFF};
  {
    std::ofstream f(targetPath, std::ios::binary);
    f.write(reinterpret_cast<const char*>(kOriginal.data()),
            static_cast<std::streamsize>(kOriginal.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::string loadError;
  CHECK(pc1500::basic::typeBasicProgramText(m->bus, m->cpu, "10 PRINT 1\n20 END\n", kCyclesPerFrame,
                                             kCyclesPerTimerTick, &loadError));
  std::string readError;
  std::vector<uint8_t> savedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE \"OUT.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Y);
  CHECK(waitForIdle(*m));

  std::vector<uint8_t> onDisk = readFile(targetPath.string());
  CHECK(ce158Program(onDisk) == savedProgram);
  CHECK(onDisk != kOriginal);
}

// SDSAVE "<filename>",-Y onto an existing file: must overwrite immediately
// with no confirmation prompt -- a single Enter (no follow-up keypress)
// must be enough to reach idle again.
void testSdsaveDashYSkipsPrompt() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdsaveDashYSkipsPrompt -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdsave_dashy");
  fs::path targetPath = sdDir / "OUT.BAS";
  const std::vector<uint8_t> kOriginal = {0xAA, 0xBB, 0xCC, 0xFF};
  {
    std::ofstream f(targetPath, std::ios::binary);
    f.write(reinterpret_cast<const char*>(kOriginal.data()),
            static_cast<std::streamsize>(kOriginal.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::string loadError;
  CHECK(pc1500::basic::typeBasicProgramText(m->bus, m->cpu, "10 PRINT 1\n20 END\n", kCyclesPerFrame,
                                             kCyclesPerTimerTick, &loadError));
  std::string readError;
  std::vector<uint8_t> savedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE \"OUT.BAS\",-Y");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));  // no prompt -- a single Enter must be enough

  std::vector<uint8_t> onDisk = readFile(targetPath.string());
  CHECK(ce158Program(onDisk) == savedProgram);
  CHECK(onDisk != kOriginal);
}

// SDSAVE with no arguments at all must raise a genuine BASIC ERROR 1
// (ERL == 1), not silently do nothing.
void testSdsaveNoArgsRaisesError1() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdsaveNoArgsRaisesError1 -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdsave_noargs_error1");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kErlAbs) == 1);
}

// SDSAVE M with a missing required argument (here: no filename/start/end
// at all, just bare "SDSAVE M") must also raise ERROR 1.
void testSdsaveMMissingArgsRaisesError1() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdsaveMMissingArgsRaisesError1 -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdsave_m_missing_args_error1");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE M");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kErlAbs) == 1);
}

// SDSAVE M "<filename>",<start>,<end>,<call> round-trip: pokes a tiny ML
// routine (LDI A,0xAB / STA (0x4600) / RTN) into RAM, saves that exact
// byte range with a call address pointing at its own start, then -- after
// clearing both the routine's own RAM and the sentinel byte it writes --
// SDLOAD M "<filename>" (no relocation argument, so header/target-address
// mode) loads it back. Checks both that the bytes reloaded correctly *and*
// that the embedded call address actually got CALLed automatically
// (0x4600 == 0xAB), exercising SD_OPEN_AND_LOAD_DO_CALL end to end.
void testSdsaveMCallAddressRoundTrip() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdsaveMCallAddressRoundTrip -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdsave_m_call_roundtrip");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  constexpr uint16_t kRoutineAddr = 0x4500;
  constexpr uint16_t kSentinelAddr = 0x4600;
  // LDI A,0xAB ; STA (0x4600) ; RTN
  const std::vector<uint8_t> kRoutine = {0xB5, 0xAB, 0xAE, 0x46, 0x00, 0x9A};
  for (size_t i = 0; i < kRoutine.size(); i++)
    m->bus.writeME0(static_cast<uint16_t>(kRoutineAddr + i), kRoutine[i]);
  m->bus.writeME0(kSentinelAddr, 0xFF);

  uint16_t endAddr = static_cast<uint16_t>(kRoutineAddr + kRoutine.size() - 1);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE M \"CALLME.BIN\"," + std::to_string(kRoutineAddr) + "," +
                   std::to_string(endAddr) + "," + std::to_string(kRoutineAddr));
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::vector<uint8_t> onDisk = readFile((sdDir / "CALLME.BIN").string());
  CHECK(onDisk == ce158File(0x42, "CALLME", kRoutineAddr, kRoutineAddr, kRoutine));

  // Clear both the routine's own RAM and the sentinel it writes, so the
  // post-load state can only match if SDLOAD M genuinely reloaded and
  // called it -- not leftover from the poke above.
  for (size_t i = 0; i < kRoutine.size(); i++) m->bus.writeME0(static_cast<uint16_t>(kRoutineAddr + i), 0xFF);
  m->bus.writeME0(kSentinelAddr, 0xFF);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD M \"CALLME.BIN\"");  // header mode -- no relocation, so it CALLs
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(payloadMatches(m->bus, kRoutineAddr, kRoutine));
  CHECK(m->bus.readME0(kSentinelAddr) == 0xAB);
  CHECK(m->cpu.s() == 0x784D);  // stack-balance regression check, see testSdloadDirectFilenameLoad
}

// SDLOAD on a filename that isn't on the card must raise a genuine BASIC
// ERROR 40 (file not found), not silently do nothing.
void testSdloadFileNotFoundRaisesError40() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadFileNotFoundRaisesError40 -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_notfound_error40");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD \"NOPE.BAS\"");  // never created in sdDir
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kErlAbs) == 40);
  CHECK(m->cpu.s() == 0x784D);  // stack-balance regression check, see testSdloadDirectFilenameLoad
}

// SDLOAD's BASIC-mode target must track the live program-start pointer at
// BASIC_PROGRAM_START_HI/LO_ABS (0x7865/0x7866), not a hardcoded 0x40C5 --
// boots with RAM shaped to approximate the CE-155 module (2K at 3800H + 6K
// at 4800H around the standard base). Confirmed live this session that the
// resulting pointer reads 0x00C5, not the real CE-155's 0x38C5: pc1500emu's
// 0000H-window extension RAM is left-aligned from address 0
// (Bus::isUnmapped, src/bus/bus.h), so it can only include, not isolate,
// 3800H-3FFFH -- a real, already-documented emulator limitation, not a bug
// in this test. A hand-built tokenized fixture (captured from a real save
// earlier this session) is used directly rather than
// typeBasicProgramText/saveBasicProgram, to keep this test isolated from
// text_loader.h's own host-side program-area functions -- those are
// covered by their own dedicated test,
// testSaveLoadBasicProgramUsesLiveProgramStartPointer, below.
void testSdloadUsesLiveProgramStartPointer() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadUsesLiveProgramStartPointer -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_live_start_ptr");
  // "10 PRINT 1" / "20 END", tokenized -- captured from a real SDSAVE this session.
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D,
                                          0x00, 0x14, 0x03, 0xF1, 0x8E, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "TEST.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom, /*extRam0000Bytes=*/16384, /*extRamExtBytes=*/10240);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  constexpr uint16_t kExpectedStart = 0x00C5;  // see this test's own comment for why not 0x38C5
  CHECK(m->bus.readME0(0x7865) == 0x00);
  CHECK(m->bus.readME0(0x7866) == 0xC5);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD \"TEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(payloadMatches(m->bus, kExpectedStart, kFixture));
}

// saveBasicProgram/loadBasicProgram -- the host-side functions behind the
// GUI's "Save BASIC"/"Load BASIC" menu items and the "savebasic"/
// "loadbasic" FIFO commands, used directly here with no expansion ROM
// involved at all (this bug predates and is independent of SD support) --
// must track the same live program-start pointer at
// BASIC_PROGRAM_START_HI/LO_ABS (0x7865/0x7866) SDLOAD does, not the
// bare-machine kBasicProgramStart constant (0x40C5). Boots with 16K of
// extension RAM at 0000H, which shifts the real pointer to 0x00C5 (see
// testSdloadUsesLiveProgramStartPointer's own comment for why not
// 0x38C5). Before the fix, saveBasicProgram read from 0x40C5 regardless
// -- a full 0x4000 away from where the program the user actually typed
// lives in this configuration -- so the saved file was whichever
// unrelated bytes happened to sit there, and loadBasicProgram wrote a
// freshly loaded file to that same wrong address instead of where the
// ROM's own line editor/LIST/RUN actually look, i.e. exactly the
// reported bug (Save BASIC "not correctly finding the program when a
// 16K expansion RAM is loaded at 0000H").
void testSaveLoadBasicProgramUsesLiveProgramStartPointer() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  std::vector<uint8_t> rom = readFile(kRomPath);
  if (rom.empty()) {
    std::printf("SKIP: testSaveLoadBasicProgramUsesLiveProgramStartPointer -- ROM1.BIN not found.\n");
    return;
  }

  auto m = bootAndSettle(rom, /*extRam0000Bytes=*/16384);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  constexpr uint16_t kExpectedStart = 0x00C5;
  CHECK(m->bus.readME0(0x7865) == 0x00);
  CHECK(m->bus.readME0(0x7866) == 0xC5);

  std::string typeError;
  CHECK(pc1500::basic::typeBasicProgramText(m->bus, m->cpu, "10 PRINT 1\n20 END\n", kCyclesPerFrame,
                                             kCyclesPerTimerTick, &typeError));

  // "10 PRINT 1" / "20 END", tokenized -- same fixture shape used elsewhere
  // in this file (see testSdloadUsesLiveProgramStartPointer's kFixture).
  const std::vector<uint8_t> kExpectedBytes = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D,
                                                0x00, 0x14, 0x03, 0xF1, 0x8E, 0x0D, 0xFF};
  CHECK(payloadMatches(m->bus, kExpectedStart, kExpectedBytes));

  fs::path savePath =
      makeTempTestDir("expansion_keyword_test_save_basic_live_start") / "SAVED.BAS";
  std::string saveError;
  CHECK(pc1500::basic::saveBasicProgram(m->bus, savePath.string().c_str(), &saveError));
  if (!saveError.empty()) std::printf("  saveError: %s\n", saveError.c_str());

  std::vector<uint8_t> savedBytes = readFile(savePath.string());
  CHECK(savedBytes == kExpectedBytes);

  // Round-trip: a fresh machine with the same RAM shape (so the live
  // pointer lands at the same 0x00C5 again), NEW0'd clean, then
  // loadBasicProgram from the file just saved -- must write to 0x00C5
  // too, not 0x40C5.
  auto m2 = bootAndSettle(rom, /*extRam0000Bytes=*/16384);
  tapKey(*m2, pc1500::Key::Cl);
  typeText(*m2, "NEW0");
  tapKey(*m2, pc1500::Key::Ent);
  CHECK(waitForIdle(*m2));

  std::string loadError;
  CHECK(pc1500::basic::loadBasicProgram(m2->bus, savePath.string().c_str(), &loadError));
  CHECK(payloadMatches(m2->bus, kExpectedStart, kExpectedBytes));
}

// SD_PARSE_QUOTED_NAME now uppercases lowercase input -- SDLOAD "test.bas"
// typed with the PC-1500's own Sml (lowercase) keyboard mode toggled on
// must still find the on-disk TEST.BAS. Sml is toggled only around the
// lowercase portion; charToTapActions maps the same physical key
// regardless of case (case is a keyboard-mode flag, not a separate
// keystroke), so this is the only way to get genuine lowercase ASCII into
// DISP_BUFFER and actually exercise the ROM's own fold-to-uppercase step.
void testSdloadUppercasesLowercaseFilename() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadUppercasesLowercaseFilename -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_lowercase");
  // "10 PRINT 1", tokenized -- same fixture shape used elsewhere in this file.
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "TEST.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  m->bus.writeME0(kErlAbs, 0xEE);  // sentinel -- neither 0 nor 40, see testSdDirectoryCommandsRaiseError1WithoutArgument

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD \"");
  tapKey(*m, pc1500::Key::Sml);
  typeText(*m, "test.bas");
  tapKey(*m, pc1500::Key::Sml);
  typeText(*m, "\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kErlAbs) != 40);  // must have found TEST.BAS, not raised ERROR 40
  std::string readError;
  std::vector<uint8_t> loadedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  CHECK(loadedProgram == kFixture);
}

// A quoted name violating the 8.3 shape (>8 name characters, >3 extension
// characters, or a second '.') raises ERROR 1 via SD_PARSE_QUOTED_NAME's
// own shape check -- the same Carry-SET path an unterminated/overlong name
// already used before this change. Uses SDMKDIR rather than SDLOAD: SDLOAD
// deliberately silently aborts on *any* malformed quoted name (a passive
// browsing command, see testSdDirectoryCommandsRaiseError1WithoutArgument's
// own comment on this established asymmetry), while SDMKDIR/SDCD/SDRMDIR/
// SDSAVE all raise a real ERROR 1, matching SD_RAISE_ERROR_1's own existing
// "malformed name" convention (an unterminated or overlong name already
// raised ERROR 1 there before this change too).
void testSdmkdirRejectsNon83ShapedNames() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdmkdirRejectsNon83ShapedNames -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdmkdir_non83");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  const char* kBadNames[] = {
      "\"TOOLONGNAME\"",   // 11-char name part, >8
      "\"TEST.TOOLONG\"",  // 7-char extension, >3
      "\"TEST.BA.S\"",     // second '.'
  };
  for (const char* arg : kBadNames) {
    m->bus.writeME0(kErlAbs, 0xEE);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, std::string("SDMKDIR ") + arg);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    CHECK(m->bus.readME0(kErlAbs) == 1);
    if (m->bus.readME0(kErlAbs) != 1) {
      std::printf("  arg=%s ERL=%d (want 1)\n", arg, m->bus.readME0(kErlAbs));
    }
  }
}

// "." and ".." must still work as SDCD's relative-path tokens after adding
// 8.3 shape validation -- they're segments that are exempt from the shape
// check entirely (see SD_PARSE_QUOTED_NAME's SD_DOT_ONLY_ABS handling).
void testSdcdDotAndDotDotStillWork() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcdDotAndDotDotStillWork -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcd_dotdot");
  fs::create_directory(sdDir / "SUBDIR");

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"SUBDIR\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.expansionMock().currentDir() == sdDir / "SUBDIR");

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \".\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  // fs::equivalent, not == -- lexically_normal() can leave a trailing
  // separator behind when collapsing a trailing "." (e.g. "SUBDIR/" rather
  // than "SUBDIR"), which resolves to the same real directory but doesn't
  // compare equal as a bare fs::path.
  CHECK(fs::equivalent(m->bus.expansionMock().currentDir(), sdDir / "SUBDIR"));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"..\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(fs::equivalent(m->bus.expansionMock().currentDir(), sdDir));
}

// SDCD's own multi-component '/'-paths still work with 8.3 shape
// validation added -- each '/'-separated segment is checked independently
// (counters reset on '/'), and a shape violation in *any* one segment
// still raises ERROR 1, matching a single-segment violation.
void testSdcdMultiSegmentPathValidatesEachSegment() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcdMultiSegmentPathValidatesEachSegment -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcd_multisegment");
  fs::create_directories(sdDir / "SUB1" / "SUB2");

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  m->bus.writeME0(kErlAbs, 0xEE);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"SUB1/SUB2\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.expansionMock().currentDir() == sdDir / "SUB1" / "SUB2");
  CHECK(m->bus.readME0(kErlAbs) != 1);

  // Second segment ("A") is fine, but the first ("LONGNAME1", 9 characters)
  // exceeds the 8-character name-part budget -- must raise ERROR 1 despite
  // the second segment being perfectly valid on its own.
  m->bus.writeME0(kErlAbs, 0xEE);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"LONGNAME1/A\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 1);
}

// '+' is this project's typable stand-in for a real FAT short name's '~'
// (see rom.asm's SD_PARSE_QUOTED_NAME comment and expansion_mock.h's
// convertPlusToTilde/convertTildeToPlus). A file with a literal '~' in its
// real on-disk name (as a normal-PC-prepared card's auto-generated FAT
// short name would have) must list with '+' in SDLS, be loadable by typing
// '+' in its place, and SDSAVE of a '+'-containing name must create a real
// file with a literal '~'.
void testSdPlusTildeTranslation() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdPlusTildeTranslation -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_plus_tilde");
  // "10 PRINT 1", tokenized -- same fixture shape used elsewhere in this file.
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "APPL~1.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  // SDLS must show "+" where the real name has "~".
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLS");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  constexpr uint16_t kBufAbs = 0x8000;  // EXP_BUFFER_START_ABS, see rom_defs.inc
  constexpr int kDirNameLen = 16;
  std::string listedName;
  for (int i = 0; i < kDirNameLen; i++) {
    listedName += static_cast<char>(m->bus.readME0(static_cast<uint16_t>(kBufAbs + 2 + i)));
  }
  while (!listedName.empty() && listedName.back() == ' ') listedName.pop_back();
  CHECK(listedName == "APPL+1.BAS");

  tapKey(*m, pc1500::Key::Ent);  // exit the browse listing
  CHECK(waitForIdle(*m));

  // SDLOAD with '+' in place of the real '~' must find the file.
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD \"APPL+1.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  std::string readError;
  std::vector<uint8_t> loadedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  CHECK(loadedProgram == kFixture);

  // SDSAVE of a '+'-containing name creates a real file with a literal '~'.
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSAVE \"NEW+2.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(fs::exists(sdDir / "NEW~2.BAS"));
  CHECK(!fs::exists(sdDir / "NEW+2.BAS"));
}

// SDRM "<name>" confirms first ("DELETE FILE? Y/N") -- pressing Y deletes
// the file.
void testSdrmDeletesWithConfirmation() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdrmDeletesWithConfirmation -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdrm_confirm");
  fs::path targetPath = sdDir / "TEST.BAS";
  { std::ofstream f(targetPath, std::ios::binary); f << "10 END\n"; }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDRM \"TEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));  // blocked on the confirmation prompt's own KEYSCAN_WAIT
  CHECK(fs::exists(targetPath));  // not deleted yet -- still just prompting

  tapKey(*m, pc1500::Key::Y);
  CHECK(waitForIdle(*m));
  CHECK(!fs::exists(targetPath));
}

// Same setup, but anything other than Y (here CL) aborts -- matches
// SDSAVE's own overwrite-prompt N-abort test.
void testSdrmNAbortsDeletion() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdrmNAbortsDeletion -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdrm_abort");
  fs::path targetPath = sdDir / "TEST.BAS";
  { std::ofstream f(targetPath, std::ios::binary); f << "10 END\n"; }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDRM \"TEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);  // anything but Y -- must abort
  CHECK(waitForIdle(*m));
  CHECK(fs::exists(targetPath));
}

// SDRM "<name>",-Y deletes immediately, no confirmation prompt.
void testSdrmDashYSkipsPrompt() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdrmDashYSkipsPrompt -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdrm_dashy");
  fs::path targetPath = sdDir / "TEST.BAS";
  { std::ofstream f(targetPath, std::ios::binary); f << "10 END\n"; }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDRM \"TEST.BAS\",-Y");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));  // no follow-up keypress -- must reach idle on its own
  CHECK(!fs::exists(targetPath));
}

// SDRM with no argument raises ERROR 1, matching SDMKDIR/SDCD/SDRMDIR's own
// convention.
void testSdrmMissingFilenameRaisesError1() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdrmMissingFilenameRaisesError1 -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdrm_noarg");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDRM");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 1);
}

// SDRM must never delete a directory -- SDRMDIR is the only sanctioned way.
// Pointed at a real (empty) directory, it must raise ERROR 40 (same
// "operation on this name failed" code SDCP/SDMV also use) and leave the
// directory untouched.
void testSdrmCannotRemoveDirectory() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdrmCannotRemoveDirectory -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdrm_dir");
  fs::create_directory(sdDir / "ADIR");

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDRM \"ADIR\",-Y");  // -Y so it doesn't block on a prompt first
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 40);
  CHECK(fs::exists(sdDir / "ADIR"));
}

// SDCP "<src>","<dest>" copies a file, leaving the source untouched.
void testSdcpCopiesFile() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcpCopiesFile -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcp");
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  m->bus.writeME0(kErlAbs, 0xEE);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCP \"SRC.BAS\",\"DEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kErlAbs) != 40);
  CHECK(readFile((sdDir / "SRC.BAS").string()) == kFixture);   // source untouched
  CHECK(readFile((sdDir / "DEST.BAS").string()) == kFixture);  // destination has the copy
}

// SDCP with a nonexistent source raises ERROR 40.
void testSdcpMissingSourceRaisesError40() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcpMissingSourceRaisesError40 -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcp_notfound");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCP \"NOPE.BAS\",\"DEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 40);
  CHECK(!fs::exists(sdDir / "DEST.BAS"));
}

// SDMV "<src>","<dest>" moves a file -- the source no longer exists
// afterward, unlike SDCP.
void testSdmvMovesFile() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdmvMovesFile -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdmv");
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDMV \"SRC.BAS\",\"DEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(!fs::exists(sdDir / "SRC.BAS"));
  CHECK(readFile((sdDir / "DEST.BAS").string()) == kFixture);
}

// SDDF stages a "<free>F / <total>T" response at EXP_SCRATCH_ABS -- checked
// by reading that staged response directly, same approach
// testSdpwdStagesCurrentDirectoryResponse uses for GET_SD_CWD.
void testSddfDisplaysFreeAndTotalSpace() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSddfDisplaysFreeAndTotalSpace -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sddf");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDDF");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  constexpr uint16_t kExpScratchAbs = 0x8100;
  uint8_t len = m->bus.readME0(kExpScratchAbs);
  CHECK(len > 0 && len <= 26);
  std::string text;
  for (uint8_t i = 0; i < len; i++) {
    text += static_cast<char>(m->bus.readME0(static_cast<uint16_t>(kExpScratchAbs + 1 + i)));
  }
  // "<free>F / <total>T" -- don't assert exact numbers (host-dependent
  // free/total space), just the shape.
  CHECK(text.find('F') != std::string::npos);
  CHECK(text.find('T') != std::string::npos);
  CHECK(text.find(" / ") != std::string::npos);
  if (text.find('F') == std::string::npos || text.find('T') == std::string::npos) {
    std::printf("  SDDF response text: \"%s\"\n", text.c_str());
  }
}

// SDMV "<src>","<dest>" where <dest> is an existing directory: the file
// lands inside it under its own original basename, matching Unix mv's
// own "move INTO a directory" behavior.
void testSdmvIntoExistingDirectory() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdmvIntoExistingDirectory -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdmv_into_dir");
  fs::create_directory(sdDir / "ARCHIVE");
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDMV \"SRC.BAS\",\"ARCHIVE\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(!fs::exists(sdDir / "SRC.BAS"));
  CHECK(readFile((sdDir / "ARCHIVE" / "SRC.BAS").string()) == kFixture);
}

// SDCP "<src>","<dest>" where <dest> is an existing directory -- same
// directory-target behavior as SDMV above, but the source stays put.
void testSdcpIntoExistingDirectory() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcpIntoExistingDirectory -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcp_into_dir");
  fs::create_directory(sdDir / "ARCHIVE");
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCP \"SRC.BAS\",\"ARCHIVE\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(readFile((sdDir / "SRC.BAS").string()) == kFixture);            // source untouched
  CHECK(readFile((sdDir / "ARCHIVE" / "SRC.BAS").string()) == kFixture);  // copy landed inside
}

// SDMV's source may itself be a relative path with "..": from inside
// SUBDIR, "../SRC.BAS" refers to the root's own copy.
void testSdmvWithDotDotRelativeSource() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdmvWithDotDotRelativeSource -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdmv_dotdot");
  fs::create_directory(sdDir / "SUBDIR");
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"SUBDIR\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDMV \"../SRC.BAS\",\"MOVED.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(!fs::exists(sdDir / "SRC.BAS"));
  CHECK(readFile((sdDir / "SUBDIR" / "MOVED.BAS").string()) == kFixture);
}

// SDCP's destination may be an absolute path from the SD root ("/...")
// even while the current directory is somewhere else entirely.
void testSdcpWithAbsoluteDestinationPath() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcpWithAbsoluteDestinationPath -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcp_absolute");
  fs::create_directory(sdDir / "SUBDIR");
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "SUBDIR" / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"SUBDIR\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCP \"SRC.BAS\",\"/ROOT.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(readFile((sdDir / "ROOT.BAS").string()) == kFixture);
}

// SDCP onto an existing destination confirms first ("FILE EXISTS.
// OVERWRITE Y/N"); pressing anything but Y aborts, leaving the existing
// destination untouched -- same shape as SDSAVE's own overwrite prompt.
void testSdcpOverwritePromptNAborts() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcpOverwritePromptNAborts -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcp_overwrite_abort");
  const std::vector<uint8_t> kSrcFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  const std::vector<uint8_t> kDestOriginal = {0xAA, 0xBB, 0xCC, 0xFF};
  {
    std::ofstream f(sdDir / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kSrcFixture.data()), static_cast<std::streamsize>(kSrcFixture.size()));
  }
  fs::path destPath = sdDir / "DEST.BAS";
  {
    std::ofstream f(destPath, std::ios::binary);
    f.write(reinterpret_cast<const char*>(kDestOriginal.data()), static_cast<std::streamsize>(kDestOriginal.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCP \"SRC.BAS\",\"DEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));  // blocked on the confirmation prompt's own KEYSCAN_WAIT

  tapKey(*m, pc1500::Key::Cl);  // anything but Y -- must abort
  CHECK(waitForIdle(*m));

  CHECK(readFile(destPath.string()) == kDestOriginal);
}

// Same setup, but pressing Y confirms the overwrite.
void testSdcpOverwritePromptYOverwrites() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcpOverwritePromptYOverwrites -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcp_overwrite_confirm");
  const std::vector<uint8_t> kSrcFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  const std::vector<uint8_t> kDestOriginal = {0xAA, 0xBB, 0xCC, 0xFF};
  {
    std::ofstream f(sdDir / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kSrcFixture.data()), static_cast<std::streamsize>(kSrcFixture.size()));
  }
  fs::path destPath = sdDir / "DEST.BAS";
  {
    std::ofstream f(destPath, std::ios::binary);
    f.write(reinterpret_cast<const char*>(kDestOriginal.data()), static_cast<std::streamsize>(kDestOriginal.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCP \"SRC.BAS\",\"DEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Y);
  CHECK(waitForIdle(*m));

  CHECK(readFile(destPath.string()) == kSrcFixture);
  CHECK(readFile((sdDir / "SRC.BAS").string()) == kSrcFixture);  // SDCP -- source untouched
}

// SDCP "<src>","<dest>",-Y onto an existing destination: overwrites
// immediately, no confirmation prompt.
void testSdcpDashYSkipsPrompt() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcpDashYSkipsPrompt -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdcp_dashy");
  const std::vector<uint8_t> kSrcFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  const std::vector<uint8_t> kDestOriginal = {0xAA, 0xBB, 0xCC, 0xFF};
  {
    std::ofstream f(sdDir / "SRC.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kSrcFixture.data()), static_cast<std::streamsize>(kSrcFixture.size()));
  }
  fs::path destPath = sdDir / "DEST.BAS";
  {
    std::ofstream f(destPath, std::ios::binary);
    f.write(reinterpret_cast<const char*>(kDestOriginal.data()), static_cast<std::streamsize>(kDestOriginal.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCP \"SRC.BAS\",\"DEST.BAS\",-Y");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));  // no follow-up keypress -- must reach idle on its own

  CHECK(readFile(destPath.string()) == kSrcFixture);
}

// SDMV onto an existing destination also confirms first, same as SDCP.
void testSdmvOverwritePromptNAborts() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdmvOverwritePromptNAborts -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdmv_overwrite_abort");
  const std::vector<uint8_t> kSrcFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  const std::vector<uint8_t> kDestOriginal = {0xAA, 0xBB, 0xCC, 0xFF};
  fs::path srcPath = sdDir / "SRC.BAS";
  {
    std::ofstream f(srcPath, std::ios::binary);
    f.write(reinterpret_cast<const char*>(kSrcFixture.data()), static_cast<std::streamsize>(kSrcFixture.size()));
  }
  fs::path destPath = sdDir / "DEST.BAS";
  {
    std::ofstream f(destPath, std::ios::binary);
    f.write(reinterpret_cast<const char*>(kDestOriginal.data()), static_cast<std::streamsize>(kDestOriginal.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDMV \"SRC.BAS\",\"DEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);  // anything but Y -- must abort
  CHECK(waitForIdle(*m));

  CHECK(readFile(destPath.string()) == kDestOriginal);
  CHECK(fs::exists(srcPath));  // SDMV aborted -- source must still be there too
}

// SDLOAD accepts an absolute path from the SD root even while the
// current directory is somewhere else -- the single-name commands
// (SDLOAD/SDSAVE/SDRM/SDCD/SDMKDIR/SDRMDIR) all gained this for free once
// ExpansionMock::resolvePath itself was unified to support it.
void testSdloadFromAbsolutePath() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdloadFromAbsolutePath -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdload_absolute");
  fs::create_directory(sdDir / "SUBDIR");
  const std::vector<uint8_t> kFixture = {0x00, 0x0A, 0x04, 0xF0, 0x97, 0x31, 0x0D, 0xFF};
  {
    std::ofstream f(sdDir / "TEST.BAS", std::ios::binary);
    f.write(reinterpret_cast<const char*>(kFixture.data()), static_cast<std::streamsize>(kFixture.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCD \"SUBDIR\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDLOAD \"/TEST.BAS\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::string readError;
  std::vector<uint8_t> loadedProgram = pc1500::basic::readBasicProgramBytes(m->bus, &readError);
  CHECK(loadedProgram == kFixture);
}

// ---------------------------------------------------------------------
// SDOPEN/SDCLOSE/SDINPUT#/SDPRINT#/SDSKIP# -- the D461H-based variable
// channel commands. Numeric round trips use the fixed variable "A"
// (confirmed live this session at 0x7900-0x7907, 8 raw decimal-float
// bytes); string round trips use "T$" (confirmed live at 0x7790, 16-byte
// capacity, zero-padded inline ASCII with no separate length field) --
// see this session's own memory notes. Reading a variable's value back is
// done by peeking its own fixed storage directly rather than via PRINT,
// since there's no existing VRAM-text-reading helper in this file.
constexpr uint16_t kVarA = 0x7900;
constexpr uint16_t kVarTDollar = 0x7790;

// SDOPEN "<name>" AS <n> creates the file and reports success (no ERROR);
// a bare SDOPEN afterward lists it as "<n>:<name>" via the same
// LIST_SD_DIR-shaped wire format SDLS itself uses.
void testSdopenCreatesFileAndListsChannel() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdopenCreatesFileAndListsChannel -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdopen_create_list");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  m->bus.writeME0(kErlAbs, 0xEE);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"CHAN1.SDF\" FOR W AS 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) != 1);
  CHECK(fs::exists(sdDir / "CHAN1.SDF"));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN");
  tapKey(*m, pc1500::Key::Ent);  // dispatch -- lists open channels
  CHECK(waitForIdle(*m));

  constexpr uint16_t kBufAbs = 0x8000;
  constexpr int kNameLen = 16;
  constexpr int kRecordSize = 30;
  uint16_t count = (static_cast<uint16_t>(m->bus.readME0(kBufAbs)) << 8) | m->bus.readME0(kBufAbs + 1);
  CHECK(count == 1);
  std::string name;
  for (int j = 0; j < kNameLen; j++) name += static_cast<char>(m->bus.readME0(kBufAbs + 2 + j));
  while (!name.empty() && name.back() == ' ') name.pop_back();
  CHECK(name == "1:CHAN1.SDF");
  if (name != "1:CHAN1.SDF") std::printf("  channel listing name: \"%s\"\n", name.c_str());
  (void)kRecordSize;

  tapKey(*m, pc1500::Key::Ent);  // exit the browse
  CHECK(waitForIdle(*m));
}

// Reusing an already-open channel number closes the previous file first
// -- the listing must show only the new file under that channel.
void testSdopenReusingChannelClosesPrevious() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdopenReusingChannelClosesPrevious -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdopen_reuse");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"FIRST.SDF\" FOR W AS 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"SECOND.SDF\" FOR W AS 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  constexpr uint16_t kBufAbs = 0x8000;
  constexpr int kNameLen = 16;
  uint16_t count = (static_cast<uint16_t>(m->bus.readME0(kBufAbs)) << 8) | m->bus.readME0(kBufAbs + 1);
  CHECK(count == 1);
  std::string name;
  for (int j = 0; j < kNameLen; j++) name += static_cast<char>(m->bus.readME0(kBufAbs + 2 + j));
  while (!name.empty() && name.back() == ' ') name.pop_back();
  CHECK(name == "1:SECOND.SDF");

  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
}

// SDCLOSE <n> closes a single channel; SDCLOSE ALL closes every open one.
void testSdcloseClosesOneAndAll() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdcloseClosesOneAndAll -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdclose");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"A.SDF\" FOR W AS 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"B.SDF\" FOR W AS 2");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCLOSE 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  constexpr uint16_t kBufAbs = 0x8000;
  {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "SDOPEN");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    uint16_t count = (static_cast<uint16_t>(m->bus.readME0(kBufAbs)) << 8) | m->bus.readME0(kBufAbs + 1);
    CHECK(count == 1);  // only B.SDF (channel 2) left open
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
  }

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDCLOSE ALL");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "SDOPEN");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    uint16_t count = (static_cast<uint16_t>(m->bus.readME0(kBufAbs)) << 8) | m->bus.readME0(kBufAbs + 1);
    CHECK(count == 0);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
  }
}

// SDPRINT#/SDINPUT# round trip a numeric variable's real value through an
// SD file, byte for byte.
void testSdprintSdinputNumericRoundTrip() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdprintSdinputNumericRoundTrip -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdprint_numeric");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "A=1500");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  std::vector<uint8_t> original;
  for (int i = 0; i < 8; i++) original.push_back(m->bus.readME0(static_cast<uint16_t>(kVarA + i)));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"NUMS.SDF\" FOR W AS 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDPRINT#1,A");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "A=0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  for (int i = 0; i < 8; i++) CHECK(m->bus.readME0(static_cast<uint16_t>(kVarA + i)) == 0);

  // Reopening channel 1 resets its own read cursor back to the start.
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"NUMS.SDF\" AS 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDINPUT#1,A");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  for (int i = 0; i < 8; i++) CHECK(m->bus.readME0(static_cast<uint16_t>(kVarA + i)) == original[i]);
}

// A POWMAN sleep keeps SDOPEN channels (2026-10-30): after a wake the
// channel is still open and SDINPUT# goes on from where it was.
void testSdopenChannelSurvivesPowman() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdopenChannelSurvivesPowman -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdopen_powman");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  auto line = [&](const char* text) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, text);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
  };
  line("NEW0");
  line("SDOPEN \"NUMS.SDF\" FOR W AS 1");
  line("A=1");
  line("SDPRINT#1,A");
  line("A=2");
  line("SDPRINT#1,A");
  std::vector<uint8_t> two;
  for (int i = 0; i < 8; i++) two.push_back(m->bus.readME0(static_cast<uint16_t>(kVarA + i)));

  line("SDOPEN \"NUMS.SDF\" AS 1");  // the read cursor back to the start
  line("SDINPUT#1,A");                // the first value, 1
  m->bus.expansionMock().simulatePowmanWake();
  line("A=0");
  line("SDINPUT#1,A");                // the second, 2: the cursor was kept
  for (int i = 0; i < 8; i++) CHECK(m->bus.readME0(static_cast<uint16_t>(kVarA + i)) == two[i]);
}

// Same round trip for a string variable (T$) -- exercises the zero-padded
// inline-ASCII storage format and the length-scan in SD_BUILD_VALUE_CHUNK.
void testSdprintSdinputStringRoundTrip() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdprintSdinputStringRoundTrip -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdprint_string");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "T$=\"HI\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"STR.SDF\" FOR W AS 3");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDPRINT#3,T$");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "T$=\"ZZ\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"STR.SDF\" AS 3");  // reopen -- resets the read cursor
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDINPUT#3,T$");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kVarTDollar + 0) == 'H');
  CHECK(m->bus.readME0(kVarTDollar + 1) == 'I');
  CHECK(m->bus.readME0(kVarTDollar + 2) == 0x00);
}

// Reading more values than a channel has stored must zero-fill numeric
// variables and blank string variables, not raise an error -- the user's
// own explicit spec.
void testSdinputEofFillsZeroAndBlank() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdinputEofFillsZeroAndBlank -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdinput_eof");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "A=999");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "T$=\"ZZ\"");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"EMPTY.SDF\" FOR W AS 1");  // freshly created -- no stored values
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  m->bus.writeME0(kErlAbs, 0xEE);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDINPUT#1,A,T$");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kErlAbs) != 1);
  CHECK(m->bus.readME0(kErlAbs) != 40);
  for (int i = 0; i < 8; i++) CHECK(m->bus.readME0(static_cast<uint16_t>(kVarA + i)) == 0);
  CHECK(m->bus.readME0(kVarTDollar + 0) == 0x00);
}

// SDSKIP# advances past whole values without transferring them; skipping
// past the end of the file must raise a genuine ERROR 40 and leave the
// read position untouched (confirmed indirectly here by checking the
// value after the failed skip is still the first stored one).
void testSdskipAdvancesAndRaisesError40PastEnd() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdskipAdvancesAndRaisesError40PastEnd -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdskip");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"SKIP.SDF\" FOR W AS 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  // Snapshot each value's own real 8-byte in-memory encoding right after
  // assignment -- comparing against these (rather than a guessed BCD byte
  // pattern) is what actually confirms SDSKIP#/SDINPUT# read back the
  // right *stored* value, independent of exactly how BASIC encodes a
  // given integer internally.
  std::vector<std::vector<uint8_t>> snapshots;
  for (int v : {1, 2, 3}) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "A=" + std::to_string(v));
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    std::vector<uint8_t> snap;
    for (int i = 0; i < 8; i++) snap.push_back(m->bus.readME0(static_cast<uint16_t>(kVarA + i)));
    snapshots.push_back(snap);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "SDPRINT#1,A");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
  }

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"SKIP.SDF\" AS 1");  // reopen -- reset read cursor to the start
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSKIP#1,2");  // skip the first two stored values (1 and 2) -- comma
                                // separator required, see SDSKIP_ROUTINE's own comment
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDINPUT#1,A");  // should read the third value (3)
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  for (int i = 0; i < 8; i++) CHECK(m->bus.readME0(static_cast<uint16_t>(kVarA + i)) == snapshots[2][i]);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"SKIP.SDF\" AS 1");  // reopen again -- reset to the start
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  m->bus.writeME0(kErlAbs, 0xEE);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDSKIP#1,5");  // only 3 values exist -- must fail all-or-nothing
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 40);

  // The failed skip must have left the read position untouched -- the very
  // next SDINPUT# should still read the *first* stored value (1).
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "A=999");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDINPUT#1,A");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  for (int i = 0; i < 8; i++) CHECK(m->bus.readME0(static_cast<uint16_t>(kVarA + i)) == snapshots[0][i]);
}

// Malformed/missing arguments to SDOPEN/SDCLOSE/SDINPUT#/SDPRINT#/SDSKIP#
// must raise a genuine BASIC ERROR 1, matching every other SD command's
// own established convention for a deliberate operation given bad input.
void testSdChannelCommandsRaiseError1OnMalformedArgument() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf(
        "SKIP: testSdChannelCommandsRaiseError1OnMalformedArgument -- ROM1.BIN and/or "
        "rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdchannel_error1");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  // SDINPUT#1/SDPRINT#1/SDSKIP#1 (channel number but no variable list/count
  // at all) are used here rather than e.g. "SDINPUT#1,A" -- the latter is
  // syntactically well-formed (it just references a channel that isn't
  // open, which raises ERROR 40, not ERROR 1 -- see SDINPUT_ROUTINE's own
  // comment on that distinction).
  for (const char* cmd : {"SDCLOSE", "SDCLOSE 0", "SDCLOSE 17", "SDINPUT#1", "SDPRINT#1", "SDSKIP#1",
                           "SDOPEN \"X.SDF\""}) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "NEW0");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));

    m->bus.writeME0(kErlAbs, 0xEE);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, cmd);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));

    CHECK(m->bus.readME0(kErlAbs) == 1);
    if (m->bus.readME0(kErlAbs) != 1) {
      std::printf("  \"%s\": ERL=%u (want 1)\n", cmd, m->bus.readME0(kErlAbs));
    }
  }
}

// A hand-crafted SD file whose stored string chunk is longer than the
// target variable's own real capacity must raise a genuine BASIC ERROR
// 42, not silently truncate or crash -- the user's own explicit spec for
// this (deliberately corrupted-file-only) case.
void testSdinputOverlongStringRaisesError42() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testSdinputOverlongStringRaisesError42 -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_sdinput_error42");
  {
    // 'S' tag, length=17 (one over T$'s own 16-byte capacity), 17 bytes of 'X'.
    std::vector<uint8_t> chunk = {'S', 17};
    chunk.insert(chunk.end(), 17, 'X');
    std::ofstream f(sdDir / "BAD.SDF", std::ios::binary);
    f.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
  }

  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDOPEN \"BAD.SDF\" AS 1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  m->bus.writeME0(kErlAbs, 0xEE);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "SDINPUT#1,T$");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(m->bus.readME0(kErlAbs) == 42);
}

// Validates STAGE_COPY_BLOCK_VERIFY_LOOP's checksum ARITHMETIC in
// isolation, added 2026-09-21 after a real per-block mismatch report
// (expected 0x8EF9, found 0x8ED1) -- the board owner's own question: is
// the ROM-side checksum *computation* itself proven correct, or could its
// own arithmetic be wrong rather than the SRAM content actually differing?
// pc1500emu's ExpansionMock doesn't implement the real BEGIN/GET_BLOCK/
// SRAM protocol, so this deliberately bypasses all of that: writes a known
// 1024-byte pattern into the data window, jumps the CPU directly into the
// verify loop (CPU register injection via cpu.setP/setX/setU -- same
// technique testSdsaveMCallAddressRoundTrip already uses for writeME0'd
// routines, just also setting registers instead of only memory), lets it
// run, and compares the result against a checksum computed independently
// right here in C++ (not by calling any shared helper) -- a genuinely
// separate implementation of "sum these 1024 bytes, 16-bit wraparound",
// so agreement here means the ASSEMBLY loop's own arithmetic is sound,
// independent of anything happening on the real SRAM chip.
void testStageBlockChecksumAlgorithmMatchesIndependentComputation() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  // rom_8800.bin only covers 0x8800+ (see build.ps1's own comment) --
  // STAGE_COPY_ROUTINE_ABS lives at 0x8500, INSIDE loadExpansionModule's
  // separately-managed, blank-0xFF-initialized "data window"
  // (0x8000-0x87FF, see bus.h's own RomModule::dataWindow), which
  // rom_8800.bin never touches. rom.bin (0x8000-anchored) is the one file
  // that actually contains those bytes -- loaded below and poked directly
  // into the data window via writeME0, the same way
  // testSdsaveMCallAddressRoundTrip pokes a hand-written routine into
  // plain RAM, so this test executes the REAL assembled routine instead
  // of the data window's default blank fill (confirmed the hard way: the
  // first version of this test skipped this step, jumped into 0xFF-filled
  // RAM instead of real code, and predictably got back 0xFFFF).
  const std::string kRomBinPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  std::vector<uint8_t> romBin = readFile(kRomBinPath);
  if (rom.empty() || expRom.empty() || romBin.empty()) {
    std::printf("SKIP: testStageBlockChecksumAlgorithmMatchesIndependentComputation -- "
                "ROM1.BIN, rom_8800.bin, and/or rom.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_stage_block_cksum_algo");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  // loadExpansionModule() was called with requirePv=false (see
  // loadExpansionRom() above) -- correct, this board's expansion module
  // runs with PV low throughout, not toggled per-entry the way a real
  // CE-150-style cartridge dance would be. Every RomModule::tryRead/
  // tryWrite call -- including the writeME0 pokes below -- silently
  // no-ops unless the bus's currently-tracked PV pin matches that,
  // though, and this test never goes through this board's own normal
  // dispatch path at all (it jumps the CPU straight into
  // STAGE_COPY_BLOCK_VERIFY_LOOP) -- so it isn't guaranteed PV is still
  // low here rather than whatever the base ROM's own (unrelated, opcode
  // 0xA8/0xB8-driven) use of the same flip-flop left it at by the end of
  // cold boot. Confirmed the hard way: even after fixing the
  // missing-routine-bytes bug above, this test still silently got back
  // 0xFFFF, because EVERY writeME0 below (loading the routine bytes, the
  // known data pattern, and zeroing the checksum cells) was failing this
  // same gating check before ever reaching a single real byte. Forcing it
  // false here, directly on the bus (the authoritative copy RomModule's
  // gating actually reads), makes every write below land for real.
  m->bus.setPv(false);

  // Addresses from rom.lst -- MUST be re-confirmed there any time rom.asm's
  // STAGE_COPY_ROUTINE_ABS block changes size at all (these are absolute,
  // not symbolic, since this test pokes the CPU directly rather than going
  // through the keyword dispatcher). Confirmed the hard way, twice: adding
  // the per-block checksum feature, and later STAGE DEBUG's own per-byte
  // copy loop, each silently shifted every address below without changing
  // this test at all, making it jump into the wrong code and fail with the
  // exact same "0xFFFF" symptom as the ORIGINAL missing-bytes bug -- a
  // stale address here is indistinguishable from a real regression unless
  // you re-check rom.lst first.
  constexpr uint16_t kStageCopyStart = 0x8400;  // STAGE_COPY_START
  constexpr uint16_t kStageCopyEnd = 0x8717;    // STAGE_COPY_END (exclusive)
  constexpr uint16_t kCksumHiAddr = 0x86B0;     // STAGE_BLOCK_CKSUM_HI
  constexpr uint16_t kCksumLoAddr = 0x86B1;     // STAGE_BLOCK_CKSUM_LO
  constexpr uint16_t kVerifyLoopAddr = 0x848D;  // STAGE_COPY_BLOCK_VERIFY_LOOP

  // rom.bin's byte 0 is address 0x8000 (see build.ps1's own comment), so
  // STAGE_COPY_START's bytes start at offset (kStageCopyStart - 0x8000).
  CHECK(romBin.size() >= static_cast<size_t>(kStageCopyEnd - 0x8000));
  for (uint16_t addr = kStageCopyStart; addr < kStageCopyEnd; addr++) {
    m->bus.writeME0(addr, romBin[static_cast<size_t>(addr - 0x8000)]);
  }

  // Known 1024-byte pattern in the payload window (0x8000-0x83FF, the same
  // region GET_BLOCK's real response would occupy) -- i & 0xFF repeating
  // four times, summed independently right here. Written AFTER the routine
  // bytes above so it isn't clobbered by them (STAGE_COPY_ROUTINE_ABS
  // starts at 0x8500, well past 0x83FF, so there's no overlap either way,
  // but this keeps the ordering obviously safe regardless).
  constexpr uint16_t kDataAddr = 0x8000;
  constexpr uint16_t kLen = 1024;
  uint16_t expectedSum = 0;
  for (uint16_t i = 0; i < kLen; i++) {
    uint8_t v = static_cast<uint8_t>(i & 0xFF);
    m->bus.writeME0(static_cast<uint16_t>(kDataAddr + i), v);
    expectedSum = static_cast<uint16_t>(expectedSum + v);
  }

  // Same pre-loop state STAGE_COPY_ROUTINE_ABS's own code sets up right
  // before entering the loop (X=data pointer, U=1024, checksum zeroed) --
  // done directly here instead of by executing that setup code, so this
  // test exercises ONLY the loop's own arithmetic, nothing upstream of it.
  m->bus.writeME0(kCksumHiAddr, 0x00);
  m->bus.writeME0(kCksumLoAddr, 0x00);
  m->cpu.setX(kDataAddr);
  m->cpu.setU(kLen);

  // BASIC's own idle loop legitimately runs with interrupts enabled
  // (IE=1, waiting on the periodic timer interrupt to wake it from HLT --
  // see this ROM's own "HLT-based... polynomial timer interrupt" idle
  // convention). Confirmed directly: without disabling interrupts here,
  // the real timer interrupt fires partway through the 20000-step budget
  // below and hijacks execution into genuine system-ROM interrupt-handler
  // code, which never returns to this routine. CPU has no public "set IE"
  // accessor, so a tiny 4-byte bootstrap (RIE, then JMP into the real
  // loop) is written into free scratch space (0x8700 -- well inside the
  // ~329 free bytes between STAGE_COPY_END and EXP_BLOCK_CHECKSUM_ABS,
  // confirmed via rom.lst) and executed for real, exactly like
  // hand-written test routines elsewhere in this file (e.g.
  // testSdsaveMCallAddressRoundTrip's own writeME0'd routine) -- this way
  // the CPU's own RIE opcode does the disabling, not a direct field poke.
  // RIE is a two-byte extended opcode (0xFD prefix + 0xBE -- see
  // CPU::step()'s own opcode==0xFD dispatch to execFD(), a separate table
  // from execPrimary()'s). Confirmed the hard way: writing bare 0xBE first
  // (no prefix) instead decoded as execPrimary's own 0xBE -- an unrelated
  // CALL-style instruction (push16(p_); p_=fetch16()) -- which consumed
  // the JMP opcode byte that followed as part of ITS OWN address operand,
  // sending P to a garbage address nowhere near the real loop.
  constexpr uint16_t kBootstrapAddr = 0x87C0;  // clear of STAGE_COPY_END (0x8785 as of this
                                                // writing -- growing with each fix, so this is
                                                // deliberately given more headroom than the bare
                                                // minimum) and still inside the 0x8500-0x87FC budget
  const std::vector<uint8_t> kBootstrap = {
      0xFD, 0xBE,                                                     // RIE
      0xBA, static_cast<uint8_t>(kVerifyLoopAddr >> 8),               // JMP
      static_cast<uint8_t>(kVerifyLoopAddr & 0xFF)};
  for (size_t i = 0; i < kBootstrap.size(); i++) {
    m->bus.writeME0(static_cast<uint16_t>(kBootstrapAddr + i), kBootstrap[i]);
  }
  m->cpu.setP(kBootstrapAddr);

  // bootAndSettle() naturally leaves the CPU halted (BASIC's own idle HLT
  // loop) -- CPU::step() is documented to return 0 and do nothing while
  // halted, so setP() alone never actually redirects execution; confirmed
  // directly (an earlier version of this test, without this line, just
  // sat at P unchanged for its first 20 "steps" before the timer
  // interrupt eventually woke it on its own).
  m->cpu.setHalted(false);

  // Stop the instant the loop itself exits (P reaches the comparison code
  // right after it, STAGE_COPY_BLOCK_VERIFY_OK's own "cpa
  // (EXP_BLOCK_CHECKSUM_ABS)" at 0x857A per rom.lst) -- STAGE_BLOCK_
  // CKSUM_HI/LO are already final at that point, and running any further
  // would fall into the mismatch/report path, which writes
  // EXP_INSTRUCTION_ABS and triggers ExpansionMock's real background-
  // thread command processing (see Bus::writeME0's own comment) -- not
  // something safe to blindly single-step through synchronously, and not
  // needed for what this test is actually checking. Confirmed the hard
  // way: an earlier version ran a fixed 20000-step budget regardless,
  // which dragged execution into exactly that path and off into
  // unrelated system-ROM territory before ever reading the checksum back.
  constexpr uint16_t kComparisonAddr = 0x84A7;  // first instruction after the loop (lda (STAGE_BLOCK_CKSUM_HI)) -- addresses updated 2026-09-24 from rom.rst
  constexpr int kMaxSteps = 20000;              // generous fallback -- the loop alone needs ~11264
  int stepsTaken = 0;
  while (m->cpu.p() != kComparisonAddr && stepsTaken < kMaxSteps) {
    stepOne(*m);
    stepsTaken++;
  }
  CHECK(m->cpu.p() == kComparisonAddr);
  if (m->cpu.p() != kComparisonAddr) {
    std::printf("  loop never reached its own exit point: P=%04X after %d steps (expected 0x%04X)\n",
                m->cpu.p(), stepsTaken, kComparisonAddr);
  }

  uint16_t foundSum = static_cast<uint16_t>((m->bus.readME0(kCksumHiAddr) << 8) |
                                             m->bus.readME0(kCksumLoAddr));
  CHECK(foundSum == expectedSum);
  if (foundSum != expectedSum) {
    std::printf("  STAGE_COPY_BLOCK_VERIFY_LOOP checksum algorithm mismatch: "
                "independently computed 0x%04X, ROM loop computed 0x%04X\n",
                expectedSum, foundSum);
  }
}

// STAGE keyword recognition -- added 2026-09 for the RP2350 ROM-to-SRAM
// redirect feature. First real-hardware attempt reported "STAGE is not a
// recognized keyword" at all; this checks the same thing here, fast and
// deterministically, before burning another hardware round-trip. STAGE's
// own no-argument query path issues EXP_COMMAND_ROM_GET_MODE (0x25), which
// ExpansionMock's own default: case reports as NOT_IMPLEMENTED (matching
// the real DoCommand()'s own default) -- STAGE_QUERY's own ROM code
// already treats that as "MODE UNKNOWN" and returns normally (see
// rom.asm's own comment on that path), so this doesn't need any new mock
// support to reach a clean, testable outcome: no ERROR 1 raised, and
// idle reached after the one dismissal keypress ECVER's own pattern needs.
void testStageQueryIsRecognizedKeyword() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testStageQueryIsRecognizedKeyword -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_stage_query");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "STAGE");
  tapKey(*m, pc1500::Key::Ent);  // dispatch STAGE (no argument -- query mode)
  CHECK(waitForIdle(*m));        // settles on STAGE_QUERY_SHOW's own KEYSCAN_WAIT

  uint8_t erlAfterDispatch = m->bus.readME0(kErlAbs);
  CHECK(erlAfterDispatch == 0);
  if (erlAfterDispatch != 0) {
    std::printf("  ERL after typing STAGE + Enter: %u (want 0 -- nonzero means "
                "the keyword table walker never reached STAGE_ROUTINE at all)\n",
                (unsigned)erlAfterDispatch);
  }

  tapKey(*m, pc1500::Key::Ent);  // dismiss STAGE_QUERY_SHOW's own message
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 0);
}

// "DEBUG" bare-word safety check -- added 2026-09-21 alongside STAGE DEBUG
// (a new argument word for the STAGE keyword's per-byte SRAM verify mode).
// This session already found MLOG's own argument vocabulary tripped over
// reserved-word collisions twice (LOG itself, then ON/OFF/CLEAR) -- cheap
// insurance to confirm "DEBUG" isn't also a real PC-1500 BASIC keyword
// before relying on it, same rigor as testMlogViewIsRecognized's own
// history. A real reserved word would raise some ERL other than 1 here (a
// genuine syntax/logic error from actually executing as its own built-in
// meaning), or execute cleanly with no error at all if it's a valid
// no-argument statement -- either way, distinguishable from ERROR 1 (bare
// SD_RAISE_ERROR_1, exactly what an unrecognized bare word not matching
// any keyword produces here).
void testDebugBareWordIsNotAReservedKeyword() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  std::vector<uint8_t> rom = readFile(kRomPath);
  if (rom.empty()) {
    std::printf("SKIP: testDebugBareWordIsNotAReservedKeyword -- ROM1.BIN not found.\n");
    return;
  }
  {
    auto m = bootAndSettle(rom);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "NEW0");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "DEBUG");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    uint8_t erl = m->bus.readME0(kErlAbs);
    std::printf("bare DEBUG -> ERL=%u\n", (unsigned)erl);
  }
  // Control: a deliberately-nonsense bare word that's definitely not any
  // real keyword. If THIS also gives ERL=0, that means bare identifiers
  // just don't error on this BASIC at all (likely parsed as an implicit
  // variable-reference expression statement, a legal no-op) -- explaining
  // DEBUG's own ERL=0 without it being reserved, rather than needing to
  // treat that as a collision the way LOG/ON/OFF genuinely were.
  {
    auto m = bootAndSettle(rom);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "NEW0");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "ZQXVK");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    uint8_t erl = m->bus.readME0(kErlAbs);
    std::printf("bare ZQXVK (control, definitely not a keyword) -> ERL=%u\n", (unsigned)erl);
  }
}

// STAGE DEBUG keyword recognition -- added 2026-09-21, the debug/per-byte-
// verify sibling of "STAGE RAM" (see STAGE_COPY_ROUTINE_ABS's own comment
// in rom.asm for why it was added: the per-block checksum feature
// narrowed a real failure to "block 0, off by 0x28 overall" but couldn't
// say which byte).
//
// 2026-09-24: now seeds the data window from rom.bin (like the real
// firmware's combined buffer image) so STAGE_COPY_ROUTINE_ABS at 0x8400 is
// real code, and checks the real outcome -- the mock implements the whole
// ROM_COPY_* sequence now. Previously the window was left 0xFF, so this
// "passed" by executing fill bytes that happened to wander back to idle
// (it printed ERL=0, not the ERL=1 its own comment expected), and broke as
// soon as the jump into the pocket moved.
void testStageDebugIsRecognizedKeyword() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.empty() || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testStageDebugIsRecognizedKeyword -- ROM1.BIN, rom_8800.bin and/or rom.bin "
                "not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_stage_debug");
  auto m = bootAndSettle(rom);
  m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(),
                             0x800);
  m->bus.expansionMock().setRootDir(sdDir);

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "STAGE DEBUG");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m, 20'000'000));  // per-byte verify copy of all 6K
  CHECK(m->bus.readME0(kErlAbs) == 0);
  CHECK(m->bus.expansionMock().romCopyBeginCount() == 1);
  CHECK(m->bus.expansionMock().romStagedVerified());
  tapKey(*m, pc1500::Key::Ent);  // dismiss "STAGE: OK"
  CHECK(waitForIdle(*m));
}

// MLOG keyword recognition/argument-parsing checks -- added 2026-09-21 after
// a real-hardware report of "MLOG INFO ON shows ERROR 1", to find bugs fast
// and deterministically instead of guessing at hand-rolled character-by-
// character ROM assembly by re-reading it. None of these need ExpansionMock
// to implement the underlying EXP_COMMAND_LOG_* wire commands -- the ROM's
// own *_DO routines never check EC_WAIT_NOT_BUSY's return status before
// showing their confirmation message (same as the STAGE query test's own
// precedent: an unimplemented command reports NOT_IMPLEMENTED, which
// callers that don't check status just plow through), so these only test
// whether the keyword parser reaches the right *_DO routine at all -- an
// ERL of 1 here can only come from MLOG_BAD_ARG's own jmp SD_RAISE_ERROR_1,
// i.e. a real parsing bug, not a missing mock.
//
// Final argument vocabulary is VIEW/VERBOSE/QUIET/RESET (see rom.asm's own
// MLOG_ROUTINE comment for the two rounds of collision bugs -- whole
// reserved words, then a word-boundary collision between two individually
// safe words -- that got the vocabulary here).
void testMlogViewIsRecognized() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testMlogViewIsRecognized -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_mlog_view");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "MLOG VIEW");
  tapKey(*m, pc1500::Key::Ent);
  for (long i = 0; i < 1'000'000; i++) stepOne(*m);
  tapKey(*m, pc1500::Key::Cl);  // leaves HELP's viewer (2026-11-18)
  CHECK(waitForIdle(*m));
  uint8_t erl = m->bus.readME0(kErlAbs);
  CHECK(erl == 0);
  if (erl != 0) {
    std::printf("  ERL after typing MLOG VIEW + Enter: %u (want 0)\n", (unsigned)erl);
  }
}

void testMlogVerboseIsRecognized() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testMlogVerboseIsRecognized -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_mlog_verbose");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "MLOG VERBOSE");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  uint8_t erl = m->bus.readME0(kErlAbs);
  CHECK(erl == 0);
  if (erl != 0) {
    std::printf("  ERL after typing MLOG VERBOSE + Enter: %u (want 0 -- nonzero means "
                "MLOG_CHECK_V's 'V' vs VIEW/VERBOSE disambiguation, or "
                "MLOG_CHECK_VERBOSE_REST, rejected it)\n", (unsigned)erl);
  }
}

void testMlogQuietIsRecognized() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testMlogQuietIsRecognized -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_mlog_quiet");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "MLOG QUIET");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  uint8_t erl = m->bus.readME0(kErlAbs);
  CHECK(erl == 0);
  if (erl != 0) {
    std::printf("  ERL after typing MLOG QUIET + Enter: %u (want 0)\n", (unsigned)erl);
  }
}

void testMlogResetIsRecognized() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testMlogResetIsRecognized -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_mlog_reset");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "MLOG RESET");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  uint8_t erl = m->bus.readME0(kErlAbs);
  CHECK(erl == 0);
  if (erl != 0) {
    std::printf("  ERL after typing MLOG RESET + Enter: %u (want 0)\n", (unsigned)erl);
  }
}

// Boot-hook STAGE (2026-09-24): BOOT_SELFCHECK_ENTRY (ROM_BASE+0AH) now
// jumps to STAGE_BOOT_ENTRY, so a reset with the module attached should
// stage the ROM into SRAM during the base ROM's own module scan and still
// finish booting normally; a second reset, and STAGE RAM typed at the
// prompt, should both skip the copy because ROM_GET_MODE now reports a
// verified copy. The module is loaded BEFORE cpu.reset() here -- every
// other test attaches it after boot via loadExpansionRom(), so the hook
// never runs for them -- with rom.bin's first 2K as the data-window seed,
// matching the real firmware's single combined buffer image, so the copy
// routine at 0x8400 is real code rather than 0xFF fill.
void testBootHookStagesRomThenSkipsOnReset() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.empty() || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testBootHookStagesRomThenSkipsOnReset -- ROM1.BIN, rom_8800.bin and/or "
                "rom.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_boot_stage");
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(),
                             0x800);
  m->bus.expansionMock().setRootDir(sdDir);
  const pc1500::ExpansionMock& mock = m->bus.expansionMock();

  // Same two-stage boot as bootAndSettle(), then the usual NEW0 dismissal --
  // reaching idle afterwards is the proof the hook returned cleanly.
  auto resetAndBoot = [&]() {
    m->cpu.reset();
    for (long c = 0; !m->cpu.halted() && c < 20'000'000; c++) stepOne(*m);
    for (long i = 0; i < 4'000'000; i++) stepOne(*m);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "NEW0");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
  };

  // MCONF AUTOSTAGE (2026-09-28) defaults to 0: the hook stages nothing.
  // (The command history off: on, the hook puts ROM1's keyboard loop into
  // the image before staging -- testCommandHistory -- and the copy below is
  // checked against the image as built.)
  m->bus.expansionMock().setConfigValue(pc1500::ExpansionMock::kConfigHistory, 0);
  resetAndBoot();
  CHECK(mock.romCopyBeginCount() == 0);
  CHECK(!mock.remapActive());

  m->bus.expansionMock().setConfigValue(pc1500::ExpansionMock::kConfigAutostage, 1);
  resetAndBoot();
  CHECK(mock.romCopyBeginCount() == 1);
  CHECK(mock.remapActive());
  CHECK(mock.romStagedVerified());
  size_t mismatches = 0;
  for (size_t i = 0; i < expRom.size(); i++) {
    if (mock.sramByte(i) != expRom[i]) mismatches++;
  }
  CHECK(mismatches == 0);
  if (mismatches != 0) std::printf("  SRAM differs from ROM image at %zu byte(s)\n", mismatches);

  // Keywords still resolve with ROM_BASE+ now answered by the SRAM copy.
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "STAGE");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 0);
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  resetAndBoot();
  CHECK(mock.romCopyBeginCount() == 1);  // verified copy already there -- skipped
  CHECK(mock.remapActive());

  // STAGE RAM with a copy already staged refreshes it (2026-09-29), from
  // the ROM region it's replacing: an out-of-date byte (as after a firmware
  // update) is put right. The image's last byte is the end of
  // STAGE_IS_STAGED, which only the boot hook runs.
  size_t last = expRom.size() - 1;
  m->bus.expansionMock().setSramByte(last, static_cast<uint8_t>(expRom[last] ^ 0xFF));
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "STAGE RAM");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m, 200'000'000));   // STAGE_SHOW_OK's own KEYSCAN_WAIT
  CHECK(m->bus.readME0(kErlAbs) == 0);
  CHECK(mock.romCopyBeginCount() == 2);  // copied again
  CHECK(mock.remapActive());
  CHECK(mock.romStagedVerified());
  CHECK(mock.sramByte(last) == expRom[last]);
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
}

// MLOGMSG (2026-09-24): its own keyword ahead of MLOG in the 'M' chain, so
// this also confirms MLOG still resolves once it's no longer the first M
// entry. Literal and string-variable forms both reach the MCU as the same
// 'S' chunk; numeric variables, empty "" and unterminated quotes are
// ERROR 1; long text is truncated to the log's 23-character width.
void testMlogmsgLogsLiteralAndStringVariable() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testMlogmsgLogsLiteralAndStringVariable -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_mlogmsg");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  const pc1500::ExpansionMock& mock = m->bus.expansionMock();

  auto run = [&](const std::string& line) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    return m->bus.readME0(kErlAbs);
  };

  run("NEW0");

  CHECK(run("MLOGMSG \"HELLO THERE\"") == 0);
  CHECK(mock.lastUserLogMessage() == "HELLO THERE");

  CHECK(run("A$=\"FROM A VARIABLE\"") == 0);
  CHECK(run("MLOGMSG A$") == 0);
  CHECK(mock.lastUserLogMessage() == "FROM A VARIABLE");

  CHECK(run("MLOGMSG \"ABCDEFGHIJKLMNOPQRSTUVWXYZ\"") == 0);
  CHECK(mock.lastUserLogMessage() == "ABCDEFGHIJKLMNOPQRSTUVW");  // 23 characters

  // MLOG still resolves as the second M entry: bare MLOG shows the
  // VERBOSE/QUIET state and waits for a key. Checked before the error
  // cases below -- ERL keeps the last error rather than resetting.
  CHECK(run("MLOG") == 0);
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  CHECK(run("MLOGMSG A") == 1);           // numeric variable
  CHECK(run("MLOGMSG \"\"") == 1);        // empty
  CHECK(run("MLOGMSG \"UNTERMINATED") == 1);
  CHECK(mock.lastUserLogMessage() == "ABCDEFGHIJKLMNOPQRSTUVW");  // none of those logged
}


// MCONF (2026-09-25): shows and sets the MCU's persisted settings. The
// keyword runs on the MCU executor (keywords.c); the mock keeps settings
// in memory. A single-setting query SHOWs "NAME=value" at 0x8000 and waits
// for a key; bare MCONF browses them all.
void testMconfShowsAndSetsSettings() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testMconfShowsAndSetsSettings -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_mconf");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  const pc1500::ExpansionMock& mock = m->bus.expansionMock();

  auto run = [&](const std::string& line) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    return m->bus.readME0(kErlAbs);
  };
  // A SHOW's text is at 0x8000; a listing's first entry at 0x8002.
  auto shown = [&](uint16_t at = 0x8000) {
    std::string text;
    for (int i = 0; i < 26; i++) text += static_cast<char>(m->bus.readME0(static_cast<uint16_t>(at + i)));
    return text.substr(0, text.find_last_not_of(' ') + 1);
  };

  run("NEW0");

  // ECVER is ROM-only now, but still shows its message and waits for a key.
  CHECK(run("ECVER") == 0);
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  // "SLEEPWAIT" also covers the detokenizer: BASIC hands it over as
  // "SLEEP" + the WAIT token.
  CHECK(run("MCONF SLEEPWAIT=1000") == 0);
  CHECK(mock.configValue(1) == 1000);
  CHECK(run("MCONF LED=0") == 0);
  CHECK(mock.configValue(0) == 0);
  CHECK(run("MCONF LOGSIZE=512") == 0);
  CHECK(mock.configValue(2) == 512);
  // AUTOSTAGE (2026-09-28): "AUTO" + BASIC's TO token + "STAGE" on the wire.
  CHECK(mock.configValue(6) == 0);
  CHECK(run("MCONF AUTOSTAGE=1") == 0);
  CHECK(mock.configValue(6) == 1);

  CHECK(run("MCONF SLEEPWAIT") == 0);
  CHECK(shown() == "SLEEPWAIT=1000");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  // HOSTNAME (2026-09-28): the BLE name, text rather than a number.
  CHECK(run("MCONF HOSTNAME") == 0);
  CHECK(shown() == "HOSTNAME=PC-1500 EMU");  // the emulator's default
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(run("MCONF HOSTNAME=\"DESK PC\"") == 0);
  CHECK(mock.hostName() == "DESK PC");
  CHECK(run("A$=\"KITCHEN\"") == 0);
  CHECK(run("MCONF HOSTNAME=A$") == 0);
  CHECK(mock.hostName() == "KITCHEN");

  // BLKBD (2026-10-04): the external keyboard's driver at the next reset.
  CHECK(run("MCONF BLKBD=1") == 0);
  CHECK(mock.configValue(7) == 1);

  // POWMANDELAY (2026-10-05): -1 (the default) is off, stored as 0xFFFF.
  CHECK(run("MCONF POWMANDELAY") == 0);
  CHECK(shown() == "POWMANDELAY=-1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(run("MCONF POWMANDELAY=60") == 0);
  CHECK(mock.configValue(8) == 60);
  CHECK(run("MCONF POWMANDELAY=-1") == 0);
  CHECK(mock.configValue(8) == 0xFFFF);
  CHECK(run("MCONF POWMANDELAY=0") == 0);
  CHECK(mock.configValue(8) == 0);

  // KBDLAYOUT (2026-10-07): the external keyboard's layout as its HID
  // country code -- 33 US (the default), 8 French, 9 German, 25 Spanish,
  // 2 Belgian.
  CHECK(run("MCONF KBDLAYOUT") == 0);
  CHECK(shown() == "KBDLAYOUT=33");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(run("MCONF KBDLAYOUT=8") == 0);
  CHECK(mock.configValue(9) == 8);

  // BRIDGEINT (2026-10-08): the SD bridge's INT pin, on by default.
  CHECK(run("MCONF BRIDGEINT") == 0);
  CHECK(shown() == "BRIDGEINT=1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(run("MCONF BRIDGEINT=0") == 0);
  CHECK(mock.configValue(11) == 0);

  CHECK(run("MCONF") == 0);  // browse: first entry is LED, the text ones last (HOSTNAME, TZ)
  CHECK(shown(0x8002) == "LED=0");
  CHECK(shown(0x8002 + 3 * 30) == "AUTOSTAGE=1");
  CHECK(shown(0x8002 + 4 * 30) == "BLKBD=1");
  CHECK(shown(0x8002 + 5 * 30) == "POWMANDELAY=0");
  CHECK(shown(0x8002 + 6 * 30) == "KBDLAYOUT=8");
  CHECK(shown(0x8002 + 7 * 30) == "HISTORY=1");  // 2026-10-07, on by default
  CHECK(shown(0x8002 + 8 * 30) == "BRIDGEINT=0");
  CHECK(shown(0x8002 + 9 * 30) == "TIMESYNC=1");  // 2026-10-08, on by default
  CHECK(shown(0x8002 + 10 * 30) == "BLDISP=0");  // every build since 2026-11-02 (ZIP's mirror), off by default
  CHECK(shown(0x8002 + 11 * 30) == "BLDEBUG=0");  // 2026-11-14, off by default
  CHECK(shown(0x8002 + 12 * 30) == "HOSTNAME=KITCHEN");  // (ZWRAP: the FL store's since 2026-11-03)
  CHECK(shown(0x8002 + 13 * 30) == "TZ=UTC");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  // Errors last -- ERL keeps the last error rather than resetting.
  CHECK(run("MCONF LED=2") == 1);          // out of range
  CHECK(mock.configValue(0) == 0);
  CHECK(run("MCONF AUTOSTAGE=2") == 1);    // 0 or 1 only
  CHECK(mock.configValue(6) == 1);
  CHECK(run("MCONF BLKBD=2") == 1);
  CHECK(mock.configValue(7) == 1);
  CHECK(run("MCONF POWMANDELAY=-2") == 1);  // -1 is the only negative
  CHECK(mock.configValue(8) == 0);
  CHECK(run("MCONF KBDLAYOUT=1") == 1);     // a country code with no layout (Arabic)
  CHECK(run("MCONF KBDLAYOUT=34") == 1);    // beyond US, the highest
  CHECK(mock.configValue(9) == 8);
  CHECK(run("MCONF BRIDGEINT=2") == 1);    // 0 or 1 only
  CHECK(mock.configValue(11) == 0);
  CHECK(run("MCONF COLOUR=1") == 1);       // unknown setting
  CHECK(run("MCONF SLEEPWAIT=") == 1);     // no value
  CHECK(mock.configValue(1) == 1000);
  CHECK(run("MCONF BLE=1") == 1);          // the BLE spike's setting is gone
  CHECK(mock.configValue(5) == 0);
  CHECK(run("MCONF HOSTNAME=\"SIXTEEN CHARS 16\"") == 1);  // too long
  CHECK(run("MCONF HOSTNAME=5") == 1);     // not text
  CHECK(run("MCONF HOSTNAME=\"\"") == 1);  // empty
  CHECK(mock.hostName() == "KITCHEN");
}



// Keywords in a running program, with BASIC expressions as arguments
// (2026-09-25): the ROM hands the MCU the statement wherever BASIC's text
// pointer is (the program line here), the MCU asks the ROM to evaluate
// anything that isn't a plain literal, and every keyword returns through
// BASIC's own end-of-statement vector, so the rest of the line and the
// next line still run. Also at the prompt: expression arguments.
void testKeywordsInProgramWithExpressions() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testKeywordsInProgramWithExpressions -- ROM1.BIN and/or rom_8800.bin not found.%c", 10);
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_program");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  const pc1500::ExpansionMock& mock = m->bus.expansionMock();
  auto run = [&](const std::string& line) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    return m->bus.readME0(kErlAbs);
  };
  auto number = [&](uint16_t at) {  // exponent, then the first mantissa byte
    return (m->bus.readME0(at) << 8) | m->bus.readME0(static_cast<uint16_t>(at + 2));
  };

  run("NEW0");
  m->bus.writeME0(kErlAbs, 0);

  // At the prompt: expressions, and a statement after ':'.
  CHECK(run("MLOGMSG \"A\"+\"B\"") == 0);
  CHECK(mock.lastUserLogMessage() == "AB");
  CHECK(run("MCONF SLEEPWAIT=2*500") == 0);
  CHECK(mock.configValue(1) == 1000);
  // A second statement after ':' at the prompt is ERROR 1 for BASIC's own
  // statements too (E=1:D=3 -- the PC-1500 doesn't run multi-statement
  // lines in immediate mode), and the keywords now end the same way.
  m->bus.writeME0(kErlAbs, 0);
  CHECK(run("E=1:D=3") == 1);
  m->bus.writeME0(kErlAbs, 0);
  CHECK(run("SDCLOSE ALL:D=4") == 1);
  m->bus.writeME0(kErlAbs, 0);

  std::string typeError;
  CHECK(pc1500::basic::typeBasicProgramText(
      m->bus, m->cpu,
      "10 SDOPEN \"PROG.SDF\" FOR W AS 1:A=5:SDPRINT #1,A*2,\"X\"+\"Y\":SDCLOSE 1\n"
      "20 F$=\"PROG.SDF\":SDOPEN F$,2:SDINPUT #2,B,T$:SDCLOSE 2:C=7\n",
      kCyclesPerFrame, kCyclesPerTimerTick, &typeError));
  tapKey(*m, pc1500::Key::Cl);
  tapKey(*m, pc1500::Key::Mode);  // PRO -> RUN mode; RUN in PRO mode is ERROR 26
  CHECK(run("RUN") == 0);
  CHECK(fs::exists(sdDir / "PROG.SDF"));
  CHECK(number(0x7908) == 0x0110);  // B = 10: exponent 1, mantissa 1.0
  CHECK(m->bus.readME0(kVarTDollar) == 'X');
  CHECK(m->bus.readME0(kVarTDollar + 1) == 'Y');
  CHECK(m->bus.readME0(kVarTDollar + 2) == 0);
  CHECK(number(0x7910) == 0x0070);  // C = 7 -- the line went on after the keywords
}

// FNCLR / FNSAVE / FNLOAD and STSAVE / STLOAD (2026-09-25). The function
// keys are the 195 bytes ending just before the BASIC program (7865H);
// FNCLR runs in the ROM alone. STLOAD writes all of 0000H-7FFFH back --
// the stack page last, from the ROM's RESTORE -- and resumes right after
// the STSAVE that made the state: at the prompt that just finishes the
// command; in a program, the program carries on from there.
void testFnKeysAndStateSaveRestore() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testFnKeysAndStateSaveRestore -- ROM1.BIN and/or rom_8800.bin not found.%c", 10);
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_fn_state");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  auto run = [&](const std::string& line) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m));
    return m->bus.readME0(kErlAbs);
  };
  auto number = [&](uint16_t at) {  // exponent, then the first mantissa byte
    return (m->bus.readME0(at) << 8) | m->bus.readME0(static_cast<uint16_t>(at + 2));
  };

  run("NEW0");
  m->bus.writeME0(kErlAbs, 0);

  // Function keys
  uint16_t start = static_cast<uint16_t>((m->bus.readME0(0x7865) << 8) | m->bus.readME0(0x7866));
  uint16_t keys = static_cast<uint16_t>(start - 195);
  for (int i = 0; i < 195; i++) m->bus.writeME0(static_cast<uint16_t>(keys + i), static_cast<uint8_t>(i * 7 + 1));
  CHECK(run("FNSAVE") == 0);
  CHECK(run("FNCLR") == 0);
  bool cleared = true;
  for (int i = 0; i < 195; i++) cleared = cleared && m->bus.readME0(static_cast<uint16_t>(keys + i)) == 0;
  CHECK(cleared);
  CHECK(m->bus.readME0(static_cast<uint16_t>(keys - 1)) != 0 || keys == 0);  // nothing before them touched
  CHECK(run("FNLOAD") == 0);
  bool restored = true;
  for (int i = 0; i < 195; i++)
    restored = restored && m->bus.readME0(static_cast<uint16_t>(keys + i)) == static_cast<uint8_t>(i * 7 + 1);
  CHECK(restored);

  // State at the prompt: variables come back, and the prompt still works.
  CHECK(run("A=5") == 0);
  CHECK(run("STSAVE") == 0);
  CHECK(run("A=9") == 0);
  CHECK(number(0x7900) == 0x0090);  // A = 9
  CHECK(run("STLOAD") == 0);
  CHECK(number(0x7900) == 0x0050);  // A = 5 again
  CHECK(run("B=2") == 0);
  CHECK(number(0x7908) == 0x0020);

  // State saved inside a program: STLOAD resumes the program after STSAVE.
  run("NEW");
  std::string typeError;
  CHECK(pc1500::basic::typeBasicProgramText(m->bus, m->cpu, "10 C=0:STSAVE:C=C+1\n", kCyclesPerFrame,
                                             kCyclesPerTimerTick, &typeError));
  tapKey(*m, pc1500::Key::Cl);
  tapKey(*m, pc1500::Key::Mode);  // PRO -> RUN mode
  CHECK(run("RUN") == 0);
  CHECK(number(0x7910) == 0x0010);  // C = 1
  CHECK(run("C=5") == 0);
  CHECK(run("STLOAD") == 0);
  CHECK(number(0x7910) == 0x0010);  // C = 0 restored, then C=C+1 ran again
}
}  // namespace

// BLE keywords (2026-09-27, RP2350/BLE_PROTOCOL.md). The mock answers the
// EXP_COMMAND_BLE_* commands with a fake peer standing in for the
// feature-server app: BLSCAN finds "MARVIN", BLPRINT/BLLIST text lands in
// bleText() with CR line ends, BLSAVE/BLLOAD use bleFiles().
struct BleFixture {
  std::unique_ptr<BootedMachine> m;
  pc1500::ExpansionMock* mock = nullptr;
  fs::path sdDir;

  // Starts `line`, lets it get into its wait, then presses BREAK the way
  // the host's F12 does (2026-09-28: BLADV/BLPUT/BLGET). Returns ERL.
  int runThenBreak(const std::string& line) {
    m->bus.writeME0(kErlAbs, 0);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    for (long i = 0; i < 200'000; i++) stepOne(*m);
    m->cpu.pressOnKey();
    m->bus.ioPort().setOnKeyLine(true);
    m->cpu.requestMI();
    m->bus.ioPort().setOnKeyLine(false);
    CHECK(waitForIdle(*m, 20'000'000));
    return m->bus.readME0(kErlAbs);
  }

  // The line's error number (0 = none). ERL keeps the last error until
  // another one, so it's cleared first.
  int run(const std::string& line, long maxInstructions = 2'000'000) {
    m->bus.writeME0(kErlAbs, 0);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m, maxInstructions));
    return m->bus.readME0(kErlAbs);
  }
  // A SHOW's text is at 0x8000; a listing's first entry at 0x8002.
  std::string shown(uint16_t at = 0x8000) {
    std::string text;
    for (int i = 0; i < 26; i++) text += static_cast<char>(m->bus.readME0(static_cast<uint16_t>(at + i)));
    return text.substr(0, text.find_last_not_of(' ') + 1);
  }
  void key(pc1500::Key k) {
    tapKey(*m, k);
    CHECK(waitForIdle(*m));
  }
  std::vector<uint8_t> program() {
    std::string error;
    return pc1500::basic::readBasicProgramBytes(m->bus, &error);
  }
  bool typeProgram(const std::string& text) {
    std::string error;
    bool ok = pc1500::basic::typeBasicProgramText(m->bus, m->cpu, text, kCyclesPerFrame, kCyclesPerTimerTick, &error);
    if (!ok) std::printf("  typeBasicProgramText: %s\n", error.c_str());
    return ok;
  }
  // Connects with BLCON and clears the text the peer has seen.
  void connect() {
    CHECK(run("BLCON \"MARVIN\"") == 0);
    CHECK(shown() == "CONNECTED: MARVIN");
    key(pc1500::Key::Ent);
    mock->clearBleText();
  }
};

// extRam0000Bytes/extRamExtBytes: expansion RAM, as bootAndSettle().
// stageable: the module loaded with the ROM image STAGE copies (rom.bin),
// as the STAGE tests load it.
static std::unique_ptr<BleFixture> bleFixture(const char* testName, size_t extRam0000Bytes = 0x4000,
                                              size_t extRamExtBytes = 0x2800, bool stageable = false,
                                              bool internalCard = false) {
  // SYSROM: another system ROM (S1500ROM.BIN, the user's A01, say)
  const char* sysRom = std::getenv("SYSROM");
  const std::string kRomPath = sysRom ? sysRom : "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  // EXPROM_DIR: another build of the ROM (rom_8800.bin, rom.bin) -- an
  // older one in a scratch copy, say, to see a test fail without a fix.
  const char* romDir = std::getenv("EXPROM_DIR");
  const std::string kRomDir =
      romDir ? romDir : "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom";
  const std::string kExpRomPath = kRomDir + "/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.size() == 0x4004) rom.erase(rom.begin(), rom.begin() + 4);    // an old SDSAVE M's header
  if (rom.size() == 0x401B) rom.erase(rom.begin(), rom.begin() + 27);  // SDSAVE M's
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: %s -- ROM1.BIN and/or rom_8800.bin not found.\n", testName);
    return nullptr;
  }
  auto f = std::make_unique<BleFixture>();
  f->m = bootAndSettle(rom, extRam0000Bytes, extRamExtBytes, pc1500::Bus::MachineVariant::PC1500, internalCard);
  f->sdDir = makeTempTestDir(testName);
  if (stageable) {
    std::vector<uint8_t> romBin = readFile(kRomDir + "/rom.bin");
    if (romBin.size() < 0x800) {
      std::printf("SKIP: %s -- rom.bin not found.\n", testName);
      return nullptr;
    }
    f->m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                                  /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                                  /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(), 0x800);
    f->m->bus.expansionMock().setRootDir(f->sdDir);
  } else {
    loadExpansionRom(*f->m, expRom, f->sdDir);
  }
  f->mock = &f->m->bus.expansionMock();
  f->run("NEW0");
  return f;
}

// BLSCAN lists the peers; C on one connects. BLCON finds one by name
// in any case; an unknown name, or text with no link, is ERROR 40.
void testBleScanConnectAndDisconnect() {
  auto f = bleFixture("testBleScanConnectAndDisconnect");
  if (!f) return;
  CHECK(f->run("BLPRINT \"X\"") == 40);  // no link yet
  CHECK(f->run("BLSCAN") == 0);
  CHECK(f->shown(0x8002) == "MARVIN");
  f->key(pc1500::Key::L);  // L is SDLOAD's key, not this one
  CHECK(!f->mock->bleConnected());
  f->key(pc1500::Key::C);
  CHECK(f->shown() == "CONNECTED: MARVIN");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->bleConnected());
  CHECK(f->run("BLDISC") == 0);
  CHECK(!f->mock->bleConnected());
  CHECK(f->run("BLCON \"marvin\"") == 0);
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->bleConnected());
  // BLCON with no name (2026-10-18): back to the last host.
  CHECK(f->run("BLDISC") == 0);
  CHECK(f->run("BLCON") == 0);
  CHECK(f->shown() == "CONNECTED: MARVIN");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->bleConnected());
  f->mock->blePeers().clear();
  CHECK(f->run("BLSCAN 1") == 0);
  CHECK(f->shown() == "BLE: NO PEERS FOUND");
  f->key(pc1500::Key::Ent);
  CHECK(f->run("BLCON \"NOBODY\"") == 40);
}

// Wi-Fi (2026-10-06, RP2350/wifi_link.h). The mock's networks stand in for
// the CYW43's: "HOST" (open) unless a test adds more. WFSCAN lists them,
// strongest first; C connects -- with the remembered password, with none
// for an open network, else after asking for one ('*'s; the left arrow
// deletes, SML gives lowercase). A network that connects is remembered;
// WFCON alone rejoins the strongest remembered one. WFSTAT is a function:
// 0 off, 2 connected.
void testWifiScanConnectAndPassword() {
  auto f = bleFixture("testWifiScanConnectAndPassword");
  if (!f) return;
  auto& nets = f->mock->wifiNetworks();
  nets.push_back({"HomeNet", -30, "WPA2", "Ab1"});
  nets.push_back({"OLDCAFE", -70, "WEP", ""});
  auto said = [&](const std::string& expr) {  // what BLPRINT expr shows the BLE peer
    f->mock->clearBleText();
    CHECK(f->run("BLPRINT " + expr) == 0);
    std::string t = f->mock->bleText();
    return t.empty() ? t : t.substr(0, t.size() - 1);
  };
  f->connect();  // BLE, only to read values with BLPRINT
  CHECK(said("WFSTAT") == "0");

  CHECK(f->run("WFSCAN") == 0);
  CHECK(f->shown(0x8002) == "HomeNet         -30 WPA2");
  f->key(pc1500::Key::C);  // secured, not remembered: asks
  CHECK(f->shown() == "PASSWORD:");
  f->key(pc1500::Key::A);
  CHECK(f->shown() == "PASSWORD: *");
  f->key(pc1500::Key::X);
  f->key(pc1500::Key::Left);  // deletes the X
  CHECK(f->shown() == "PASSWORD: *");
  f->key(pc1500::Key::Sml);
  f->key(pc1500::Key::B);  // lowercase
  f->key(pc1500::Key::Sml);
  f->key(pc1500::Key::Digit1);
  CHECK(f->shown() == "PASSWORD: ***");
  f->key(pc1500::Key::Ent);
  CHECK(f->shown() == "CONNECTED: 192.168.1.15");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->wifiConnectedSsid() == "HomeNet");
  CHECK(f->mock->wifiRemembered("HomeNet") && *f->mock->wifiRemembered("HomeNet") == "Ab1");
  CHECK(said("WFSTAT") == "2");
  CHECK(f->run("WFSCAN") == 0);  // remembered: marked, and no question
  CHECK(f->shown(0x8002) == "HomeNet         -30 WPA2*");
  f->key(pc1500::Key::C);
  CHECK(f->shown() == "CONNECTED: 192.168.1.15");
  f->key(pc1500::Key::Ent);

  CHECK(f->run("WFDISC") == 0);
  CHECK(f->mock->wifiConnectedSsid().empty());
  CHECK(said("WFSTAT") == "0");
  CHECK(f->run("WFCON") == 0);  // the strongest remembered network
  CHECK(f->shown() == "CONNECTED: 192.168.1.15");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->wifiConnectedSsid() == "HomeNet");

  // WFCONFIG (2026-10-18): the interface's settings, a listing to step
  // through; not connected, it says so.
  CHECK(f->run("WFCONFIG") == 0);
  CHECK(f->shown(0x8002).rfind("IP ADDRESS   ", 0) == 0);  // a listing: [count hi][count lo], then records
  CHECK(f->shown(0x8002 + 30) == "SUBNET MASK  255.255.255.0");
  f->key(pc1500::Key::Cl);
  CHECK(f->run("WFCONFIG 1") == 1);
  CHECK(f->run("WFDISC") == 0);
  CHECK(f->run("WFCONFIG") == 0);
  CHECK(f->shown() == "WIFI: NOT CONNECTED");
  f->key(pc1500::Key::Ent);
  CHECK(f->run("WFCON") == 0);
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->wifiConnectedSsid() == "HomeNet");

  // BREAK at the password gives up; so does ENTER with nothing typed.
  CHECK(f->run("WFFORGET \"homenet\"") == 0);
  CHECK(!f->mock->wifiRemembered("HomeNet"));
  CHECK(f->run("WFCON \"HOMENET\"") == 0);  // any case
  CHECK(f->shown() == "PASSWORD:");
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 0);

  // A WEP network is refused: the reason, then ERROR 40.
  CHECK(f->run("WFSCAN") == 0);
  f->key(pc1500::Key::Down);
  f->key(pc1500::Key::Down);
  CHECK(f->shown(0x8002 + 2 * 30) == "OLDCAFE         -70 WEP");
  f->key(pc1500::Key::C);
  CHECK(f->shown() == "WIFI: WEP NOT SUPPORTED");
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 40);
}

// WFSTAT is a function: alone at the prompt, or in an assignment, no
// error. MLOG CLEAR is MLOG RESET's new name (2026-10-06); both work.
void testWifiStatAndMlogClear() {
  auto f = bleFixture("testWifiStatAndMlogClear");
  if (!f) return;
  CHECK(f->run("WFSTAT") == 0);
  CHECK(f->run("S=WFSTAT") == 0);
  CHECK(f->run("MLOG CLEAR") == 0);
  CHECK(f->run("MLOG RESET") == 0);
}

// WFCON by name: an open network needs no password; a wrong one, or a
// network that isn't there, says so, then ERROR 40. The arguments are any
// string expressions, so a password can hold lowercase (CHR$). WFFORGET
// forgets one, ERROR 40 if it isn't remembered, or all after a Y.
void testWifiConnectByNameAndForget() {
  auto f = bleFixture("testWifiConnectByNameAndForget");
  if (!f) return;
  f->mock->wifiNetworks().push_back({"HomeNet", -30, "WPA2", "Ab1"});
  CHECK(f->run("WFCON") == 0);  // nothing remembered yet
  CHECK(f->shown() == "WIFI: NO KNOWN NETWORK");
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 40);

  CHECK(f->run("WFCON \"HOST\"") == 0);
  CHECK(f->shown() == "CONNECTED: 192.168.1.15");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->wifiConnectedSsid() == "HOST");

  CHECK(f->run("WFCON \"HOMENET\",\"AB1\"") == 0);
  CHECK(f->shown() == "WIFI: WRONG PASSWORD");
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 40);
  CHECK(f->mock->wifiConnectedSsid().empty());

  CHECK(f->run("A$=\"HOMENET\"") == 0);
  CHECK(f->run("B$=\"A\"+CHR$ 98+\"1\"") == 0);
  CHECK(f->run("WFCON A$,B$") == 0);
  CHECK(f->shown() == "CONNECTED: 192.168.1.15");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->wifiConnectedSsid() == "HomeNet");

  CHECK(f->run("WFCON \"NOBODY\"") == 0);
  CHECK(f->shown() == "WIFI: NETWORK NOT FOUND");
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 40);

  CHECK(f->run("WFFORGET \"NOBODY\"") == 40);
  CHECK(f->run("WFFORGET \"host\"") == 0);
  CHECK(!f->mock->wifiRemembered("HOST"));
  CHECK(f->mock->wifiRemembered("HomeNet"));
  CHECK(f->run("WFFORGET") == 0);
  CHECK(f->shown() == "FORGET ALL NETWORKS Y/N");
  f->key(pc1500::Key::Y);
  CHECK(!f->mock->wifiRemembered("HomeNet"));
  CHECK(f->run("WFDISC 1") == 1);  // no arguments
}

// BLPRINT: ';' runs values together, ',' pads to the next 13-column zone,
// a trailing separator leaves the line open; each statement's text is sent
// when it ends. Numbers read exactly as STR$ writes them (the ROM's own
// conversion), and it works inside a program.
void testBlePrintText() {
  auto f = bleFixture("testBlePrintText");
  if (!f) return;
  f->connect();
  CHECK(f->run("BLPRINT \"HELLO WORLD\"") == 0);
  CHECK(f->mock->bleText() == "HELLO WORLD\r");
  f->mock->clearBleText();
  CHECK(f->run("BLPRINT \"A\";1;\"B\"") == 0);
  CHECK(f->mock->bleText() == "A1B\r");
  f->mock->clearBleText();
  CHECK(f->run("BLPRINT \"A\",\"B\"") == 0);
  CHECK(f->mock->bleText() == "A            B\r");
  f->mock->clearBleText();
  CHECK(f->run("BLPRINT \"AB\";") == 0);
  CHECK(f->run("BLPRINT \"CD\"") == 0);
  CHECK(f->run("BLPRINT") == 0);
  CHECK(f->mock->bleText() == "ABCD\r\r");

  // BLCLC: a form feed, which clears the app's console; BLPRINT CHR$(12)
  // is the same thing spelled out. BLCLS (2026-10-18) clears its screen
  // pane instead: a DISPLAY CLEAR record, no text.
  f->mock->clearBleText();
  CHECK(f->run("BLCLC") == 0);
  CHECK(f->mock->bleText() == "\f");
  CHECK(f->run("BLPRINT CHR$(12);") == 0);
  CHECK(f->mock->bleText() == "\f\f");
  CHECK(f->run("BLCLC 1") == 1);
  int clears = f->mock->bleScreenClears();
  CHECK(f->run("BLCLS") == 0);
  CHECK(f->mock->bleScreenClears() == clears + 1);
  CHECK(f->mock->bleText() == "\f\f");
  CHECK(f->run("BLCLS 1") == 1);
  // CHR$ leaves C1H, not D0H, in the arithmetic register (TRM p.123); the
  // ROM hands it over as a string all the same.
  f->mock->clearBleText();
  CHECK(f->run("BLPRINT CHR$(65);\"B\"") == 0);
  CHECK(f->mock->bleText() == "AB\r");

  // Held in a variable first: STR$ of an expression works from the
  // unrounded intermediate (1/7 -> ...428), while an evaluated value --
  // what BLPRINT and PRINT get -- is rounded to 10 digits (...429).
  for (const char* e : {"1500", "-5", "0", "1", "100000", "9999999999", "-9999999999", "99999999999", "1/3", "-1/3",
                        "0.5", "-0.5", "0.05", "1/7", "1/70", "0.123456789", "-0.123456789", "0.1234567891",
                        "1E-9", "-1E-9", "1E-10", "1.5E-9", "0.000000012", "0.0000000123", "2/3*1E-5", "1/7*1E5",
                        "1/7*1E9", "1/7*1E10", "1E10", "-1E10", "1.234E9", "-1.234E-12", "12345678901", "1/7*1E12",
                        "0.001", "0.0001234", "123.456", "-0.25", "1E99", "-1E-99", "&FF", "32767*2"}) {
    std::string expr = e;
    int setErl = f->run("A=" + expr);
    CHECK(setErl == 0);
    if (setErl != 0) std::printf("  A=%s: ERL %d\n", e, setErl);
    f->mock->clearBleText();
    int printErl = f->run("BLPRINT A");
    CHECK(printErl == 0);
    if (printErl != 0) std::printf("  BLPRINT A (A=%s): ERL %d\n", e, printErl);
    std::string ours = f->mock->bleText();
    f->mock->clearBleText();
    CHECK(f->run("BLPRINT STR$(A)") == 0);
    std::string rom = f->mock->bleText();
    CHECK(ours == rom);
    if (ours != rom) std::printf("  BLPRINT %s: ours [%s], STR$ [%s]\n", e, ours.c_str(), rom.c_str());
  }

  f->mock->clearBleText();
  CHECK(f->typeProgram("10 FOR I=1 TO 3\n20 BLPRINT \"LINE \";I\n30 NEXT I\n"));
  f->key(pc1500::Key::Cl);
  f->key(pc1500::Key::Mode);  // PRO -> RUN mode; RUN in PRO mode is ERROR 26
  int erl = f->run("RUN");
  CHECK(erl == 0);
  CHECK(f->mock->bleText() == "LINE 1\rLINE 2\rLINE 3\r");
  if (erl != 0 || f->mock->bleText() != "LINE 1\rLINE 2\rLINE 3\r")
    std::printf("  RUN: ERL %d, text [%s], program %zu bytes\n", erl, f->mock->bleText().c_str(), f->program().size());
}

// BLLIST sends the program as text, spaced exactly as pc1500emu's own
// detokenizer lists a program file; BLLIST from,to limits the lines.
void testBleListMatchesDetokenizer() {
  auto f = bleFixture("testBleListMatchesDetokenizer");
  if (!f) return;
  f->connect();
  CHECK(f->typeProgram(
      "10 PRINT A;\"X Y\":GOTO 10\n20 IF A=1 THEN 30\n30 FOR I=1 TO 10 STEP 2:NEXT I\n"
      "40 REM HELLO  THERE\n50 A$=STR$(LEN(\"AB\"))+CHR$(65)\n"));
  CHECK(f->run("BLLIST") == 0);
  std::string expected, error;
  CHECK(pc1500::basic::detokenizeBasicProgram(f->program(), &expected, &error));
  std::string ours = f->mock->bleText();
  std::replace(ours.begin(), ours.end(), '\r', '\n');
  CHECK(ours == expected);
  if (ours != expected) std::printf("  BLLIST:\n%s  detokenizer:\n%s", ours.c_str(), expected.c_str());

  f->mock->clearBleText();
  CHECK(f->run("BLLIST 20,30") == 0);
  CHECK(f->mock->bleText().rfind("20 ", 0) == 0);
  CHECK(f->mock->bleText().find("\r30 ") != std::string::npos);
  CHECK(f->mock->bleText().find("40 ") == std::string::npos);
}

// BLLIST honors BREAK (2026-10-07): it checks after each TEXT frame (1000
// bytes) it sends, so a long program stops a frame in -- the text out so
// far whole, back at BASIC's prompt with no error.
void testBleListBreak() {
  auto f = bleFixture("testBleListBreak");
  if (!f) return;
  f->connect();
  std::string program;
  for (int n = 10; n <= 3000; n += 10) program += std::to_string(n) + " REM 0123456789ABCDEFGHIJ\n";
  CHECK(f->typeProgram(program));
  f->m->bus.writeME0(kErlAbs, 0);
  tapKey(*f->m, pc1500::Key::Cl);
  typeText(*f->m, "BLLIST");
  // Enter let go at once, not tapKey's idle frames after it: those alone
  // would see a few frames through.
  runKeyAction(*f->m, pc1500::Key::Ent, true, pc1500::basic::kTapFrames);
  runKeyAction(*f->m, pc1500::Key::Ent, false, 0);
  for (long i = 0; i < 20'000'000 && f->mock->bleText().empty(); i++) stepOne(*f->m);
  CHECK(!f->mock->bleText().empty());  // the first frame is out
  f->m->cpu.pressOnKey();
  f->m->bus.ioPort().setOnKeyLine(true);
  f->m->cpu.requestMI();
  f->m->bus.ioPort().setOnKeyLine(false);
  CHECK(waitForIdle(*f->m, 20'000'000));
  CHECK(f->m->bus.readME0(kErlAbs) == 0);
  const std::string& text = f->mock->bleText();
  std::printf("  %zu bytes listed before BREAK\n", text.size());
  CHECK(text.find("3000 REM") == std::string::npos);  // stopped well short of the end
  CHECK(!text.empty() && text.back() == '\r');         // ...at a line's end
  CHECK(f->run("BLLIST 2990,3000") == 0);  // and listing still works afterwards
  CHECK(f->mock->bleText().find("\r3000 REM") != std::string::npos);
}

// BLSAVE/BLLOAD move the same bytes SDSAVE writes; an existing file asks
// before overwriting (N keeps it, Y or -Y replaces it); M files carry the
// [start][call] header. A missing file, or a link that drops part-way,
// is ERROR 40 and leaves no partial file behind.
void testBleSaveLoad() {
  auto f = bleFixture("testBleSaveLoad");
  if (!f) return;
  f->connect();
  CHECK(f->typeProgram("10 PRINT 1\n20 END\n"));
  std::vector<uint8_t> original = f->program();
  CHECK(f->run("BLSAVE \"T\"") == 0);
  CHECK(ce158Program(f->mock->bleFiles()["T"]) == original);

  CHECK(f->run("NEW") == 0);
  CHECK(f->run("BLLOAD \"T\"") == 0);
  CHECK(f->program() == original);

  CHECK(f->typeProgram("30 BEEP 1\n"));
  std::vector<uint8_t> changed = f->program();
  CHECK(f->run("BLSAVE \"T\"") == 0);
  CHECK(f->shown() == "FILE EXISTS. OVERWRITE Y/N");
  f->key(pc1500::Key::N);
  CHECK(ce158Program(f->mock->bleFiles()["T"]) == original);
  CHECK(f->run("BLSAVE \"T\"") == 0);
  f->key(pc1500::Key::Y);
  CHECK(ce158Program(f->mock->bleFiles()["T"]) == changed);
  CHECK(f->run("BLSAVE \"T\",-Y") == 0);
  CHECK(ce158Program(f->mock->bleFiles()["T"]) == changed);

  CHECK(f->run("POKE &4400,1,2,3,4") == 0);
  CHECK(f->run("BLSAVE M \"MC\",&4400,&4403,&4401") == 0);
  CHECK(f->mock->bleFiles()["MC"] == ce158File(0x42, "MC", 0x4400, 0x4401, {1, 2, 3, 4}));
  CHECK(f->run("POKE &4400,0,0,0,0") == 0);
  f->mock->bleFiles()["MC"] = {0x44, 0x00, 0x00, 0x00, 5, 6, 7, 8};  // no CALL
  CHECK(f->run("BLLOAD M \"MC\"") == 0);
  CHECK(f->m->bus.readME0(0x4400) == 5 && f->m->bus.readME0(0x4403) == 8);

  CHECK(f->run("BLLOAD \"NOPE\"") == 40);
  f->mock->setBleLinkDropAfter(4);
  CHECK(f->run("BLSAVE \"U\"") == 40);
  CHECK(f->mock->bleFiles().count("U") == 0);
  int erl = f->run("BLCON \"MARVIN\"");
  CHECK(erl == 0);
  if (erl != 0) std::printf("  BLCON after a drop: ERL %d, shown [%s]\n", erl, f->shown().c_str());
  f->key(pc1500::Key::Ent);
  f->mock->setBleLinkDropAfter(4);
  CHECK(f->run("BLLOAD \"T\"") == 40);
}

// The CE-158's file format (2026-12-30, ce158_file.h). Its samples are from
// a CE-158 user: SETDEV CO and CSAVE on the PC-1500.
void testCe158Files() {
  auto f = bleFixture("testCe158Files");
  if (!f) return;
  pc1500::Bus& bus = f->m->bus;
  auto write = [&](const char* name, const std::vector<uint8_t>& b) {
    std::ofstream out(f->sdDir / name, std::ios::binary);
    out.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
  };
  auto onCard = [&](const char* name) { return readFile((f->sdDir / name).string()); };
  auto at4400 = [&](std::vector<uint8_t> want) {
    for (size_t i = 0; i < want.size(); i++)
      if (bus.readME0(static_cast<uint16_t>(0x4400 + i)) != want[i]) return false;
    return true;
  };
  auto clear = [&]() {
    for (uint16_t a = 0x4400; a < 0x4480; a++) bus.writeME0(a, 0xEE);
  };
  const std::vector<uint8_t> hello = {
      0x01, 0x40, 0x43, 0x4F, 0x4D, 0x48, 0x45, 0x4C, 0x4C, 0x4F, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC5, 0x00, 0x24, 0x00, 0xEA, 0x00,
      0x0A, 0x1A, 0xF0, 0x97, 0x22, 0x48, 0x45, 0x4C, 0x4C, 0x4F, 0x20, 0x46, 0x52, 0x4F,
      0x4D, 0x20, 0x54, 0x48, 0x45, 0x20, 0x43, 0x45, 0x2D, 0x31, 0x35, 0x38, 0x22, 0x0D,
      0x00, 0x14, 0x05, 0xF1, 0x92, 0x31, 0x30, 0x0D};
  const std::vector<uint8_t> helloProgram = ce158Program(hello);
  CHECK(!helloProgram.empty());

  // BASIC: SDLOAD, SDLOAD M and the file's old format all give the program
  write("HELLO.BAS", hello);
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("SDLOAD \"HELLO.BAS\"") == 0);
  CHECK(f->program() == helloProgram);
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("SDLOAD M \"HELLO.BAS\"") == 0);
  CHECK(f->program() == helloProgram);
  // ...saved again it's the same file, but for this machine's addresses
  CHECK(f->run("SDSAVE \"HELLO2.BAS\"") == 0);
  std::vector<uint8_t> again = onCard("HELLO2.BAS");
  CHECK(again.size() == hello.size());
  CHECK(ce158Program(again) == helloProgram);
  CHECK(again.size() > 27 && again[0x17] == hello[0x17] && again[0x18] == hello[0x18]);
  const unsigned from = again[0x15] << 8 | again[0x16], to = again[0x19] << 8 | again[0x1A];
  CHECK(from == (bus.readME0(0x7865) << 8 | bus.readME0(0x7866)));
  CHECK(to == from + hello.size() - 27);
  CHECK(std::string(again.begin() + 5, again.begin() + 12) == std::string("HELLO2\0", 7));
  // the old format still loads
  write("OLD.BAS", helloProgram);
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("SDLOAD \"OLD.BAS\"") == 0);
  CHECK(f->program() == helloProgram);

  // machine code: to its address, CALLed at its start; FFFFH or 0 no CALL
  const std::vector<uint8_t> code = {0xB5, 0xAB, 0xAE, 0x44, 0x40, 0x9A};  // LDI A,AB; STA (4440); RTN
  write("C.BIN", ce158File(0x42, "C", 0x4400, 0x4400, code));
  write("N.BIN", ce158File(0x42, "N", 0x4400, 0xFFFF, code));
  write("Z.BIN", ce158File(0x42, "Z", 0x4400, 0, code));
  for (const char* line : {"SDLOAD \"C.BIN\"", "SDLOAD M \"C.BIN\""}) {
    clear();
    CHECK(f->run(line) == 0);
    CHECK(at4400(code) && bus.readME0(0x4406) == 0xEE && bus.readME0(0x4440) == 0xAB);
  }
  for (const char* line : {"SDLOAD M \"N.BIN\"", "SDLOAD M \"Z.BIN\"", "SDLOAD \"N.BIN\""}) {
    clear();
    CHECK(f->run(line) == 0);
    CHECK(at4400(code) && bus.readME0(0x4406) == 0xEE && bus.readME0(0x4440) == 0xEE);
  }
  // to an address given: the bytes, no header, no CALL
  clear();
  CHECK(f->run("SDLOAD M \"C.BIN\",&4410") == 0);
  CHECK(bus.readME0(0x440F) == 0xEE && bus.readME0(0x4410) == 0xB5 && bus.readME0(0x4415) == 0x9A);
  CHECK(bus.readME0(0x4416) == 0xEE && bus.readME0(0x4440) == 0xEE);
  CHECK(f->program() == helloProgram);

  // SDSAVE M: FFFFH with no CALL address, and past one transfer's size
  clear();
  CHECK(f->run("SDSAVE M \"S.BIN\",&4400,&4403") == 0);
  CHECK(onCard("S.BIN") == ce158File(0x42, "S", 0x4400, 0xFFFF, {0xEE, 0xEE, 0xEE, 0xEE}));
  CHECK(f->run("SDSAVE M \"ROM.BIN\",&C000,&FFFF") == 0);
  std::vector<uint8_t> romFile = onCard("ROM.BIN");
  CHECK(romFile.size() == 0x4000 + 27);
  bool same = romFile.size() == 0x4000 + 27;
  for (unsigned i = 0; same && i < 0x4000; i++) same = romFile[27 + i] == bus.readME0(static_cast<uint16_t>(0xC000 + i));
  CHECK(same);
  std::vector<uint8_t> big;
  for (unsigned i = 0; i < 5000; i++) big.push_back(static_cast<uint8_t>(i * 7 + (i >> 8)));
  write("BIG.BIN", ce158File(0x42, "BIG", 0x2000, 0xFFFF, big));
  CHECK(f->run("SDLOAD M \"BIG.BIN\"") == 0);
  same = true;
  for (unsigned i = 0; i < big.size(); i++) same = same && bus.readME0(static_cast<uint16_t>(0x2000 + i)) == big[i];
  CHECK(same);

  // bytes after the length are left; a file short of it, reserve memory and
  // variables are ERROR 40, the program as it was
  std::vector<uint8_t> more = hello;
  more.insert(more.end(), 3000, 0x1A);
  write("MORE.BAS", more);
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("SDLOAD \"MORE.BAS\"") == 0);
  CHECK(f->program() == helloProgram);
  write("SHORT.BAS", std::vector<uint8_t>(hello.begin(), hello.end() - 5));
  CHECK(f->run("SDLOAD \"SHORT.BAS\"") == 40);
  CHECK(f->program() == helloProgram);
  clear();
  std::vector<uint8_t> shortM = ce158File(0x42, "X", 0x4400, 0x4400, code);
  shortM.pop_back();
  write("SHORTM.BIN", shortM);
  CHECK(f->run("SDLOAD \"SHORTM.BIN\"") == 40);
  CHECK(at4400({0xEE, 0xEE}));
  CHECK(f->run("SDLOAD M \"SHORTM.BIN\"") == 40);
  CHECK(bus.readME0(0x4440) == 0xEE);  // not CALLed
  for (uint8_t type : {uint8_t{0x41}, uint8_t{0x48}}) {
    write("T.BIN", ce158File(type, "T", 0x4400, 0x4400, code));
    clear();
    CHECK(f->run("SDLOAD \"T.BIN\"") == 40);
    CHECK(f->run("SDLOAD M \"T.BIN\"") == 40);
    CHECK(at4400({0xEE, 0xEE}));
  }
  CHECK(f->program() == helloProgram);
  CHECK(f->run("SDLOAD \"HELLO.BAS\"") == 0);  // and loading still works after them

  // CE158_SAMPLES=<folder>: real files, each loaded and, if BASIC, saved again
  if (const char* dir = std::getenv("CE158_SAMPLES")) {
    for (const auto& entry : fs::directory_iterator(dir)) {
      const std::string name = entry.path().filename().string();
      const std::vector<uint8_t> file = readFile(entry.path().string());
      write(name.c_str(), file);
      CHECK(f->run("NEW") == 0);
      const int erl = f->run("SDLOAD \"" + name + "\"");
      std::string what;
      if (file[1] == 0x40) {
        std::string error;
        pc1500::basic::detokenizeBasicProgram(f->program(), &what, &error);
        CHECK(f->program().size() == ce158Program(file).size());  // (CE-150 codes are this module's now)
        CHECK(f->run("SDSAVE \"AGAIN.BAS\",-Y") == 0);
        CHECK(ce158Program(onCard("AGAIN.BAS")) == ce158Program(file));
      } else {
        size_t same = 0;
        for (size_t i = 27; i < file.size(); i++)
          same += bus.readME0(static_cast<uint16_t>((file[0x15] << 8 | file[0x16]) + i - 27)) == file[i];
        what += std::to_string(same) + " of " + std::to_string(file.size() - 27) + " bytes there\n";
      }
      std::printf("  %s: ERL %d\n%s", name.c_str(), erl, what.c_str());
    }
    CHECK(f->run("NEW") == 0);
    CHECK(f->run("SDLOAD \"HELLO.BAS\"") == 0);
  }

  // over BLE: by the header, whatever kind the peer says
  f->connect();
  auto& files = f->mock->bleFiles();
  files["H"] = hello;
  files["C"] = ce158File(0x42, "C", 0x4400, 0x4400, code);
  files["MORE"] = more;
  for (bool unknown : {false, true}) {
    f->mock->setBleKindUnknown(unknown);
    CHECK(f->run("NEW") == 0);
    CHECK(f->run("BLLOAD \"H\"") == 0);
    CHECK(f->program() == helloProgram);
    clear();
    CHECK(f->run("BLLOAD \"C\"") == 0);
    CHECK(at4400(code) && bus.readME0(0x4440) == 0xAB);
    CHECK(f->program() == helloProgram);
  }
  f->mock->setBleKindUnknown(false);
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("BLLOAD M \"MORE\"") == 0);
  CHECK(f->program() == helloProgram);
  CHECK(f->run("NEW") == 0);
  f->mock->bleOfferToUs(1, "", hello);  // a peer that doesn't know the format
  CHECK(f->run("BLGET") == 0);
  CHECK(f->program() == helloProgram);
  clear();
  f->mock->bleOfferToUs(1, "", files["C"]);
  CHECK(f->run("BLGET") == 0);
  CHECK(at4400(code) && bus.readME0(0x4440) == 0xAB);
}

// SDLOAD/BLLOAD without M (2026-11-16): the file says what it is. On the
// card the MCU reads it through (keywords.c file_is_basic()): BASIC's own
// line layout ending in FF is BASIC, anything else M by its header. Over
// BLE the server's kind says; an old server's "unknown" is BASIC, as
// before. M, M name and M name,addr are as they were.
void testLoadWithoutMLooksAtFile() {
  auto f = bleFixture("testLoadWithoutMLooksAtFile");
  if (!f) return;
  pc1500::Bus& bus = f->m->bus;
  auto write = [&](const fs::path& p, const std::vector<uint8_t>& b) {
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
  };
  // load 4400H, CALL 4403H: an RTN there
  const std::vector<uint8_t> mFile = {0x44, 0x00, 0x44, 0x03, 1, 2, 3, 0x9A};
  auto mLoaded = [&]() {
    return bus.readME0(0x4400) == 1 && bus.readME0(0x4402) == 3 && bus.readME0(0x4403) == 0x9A;
  };
  auto mClear = [&]() {
    for (uint16_t a = 0x4400; a < 0x4404; a++) bus.writeME0(a, 0);
  };

  CHECK(f->typeProgram("10 PRINT 1\n20 END\n"));
  std::vector<uint8_t> original = f->program();
  CHECK(f->run("SDSAVE \"P.BAS\"") == 0);
  write(f->sdDir / "M.BIN", mFile);

  // named, card
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("SDLOAD \"P.BAS\"") == 0);
  CHECK(f->program() == original);
  mClear();
  CHECK(f->run("SDLOAD \"M.BIN\"") == 0);
  CHECK(mLoaded());
  CHECK(f->program() == original);  // not loaded over the program
  CHECK(f->run("SDSAVE") == 0);     // a bare SDSAVE still means the last BASIC load
  CHECK(f->shown() == "FILE EXISTS. OVERWRITE Y/N");
  f->key(pc1500::Key::N);

  // browse, card: the M file alone in its folder
  fs::create_directories(f->sdDir / "AUTO");
  write(f->sdDir / "AUTO" / "M2.BIN", mFile);
  CHECK(f->run("SDCD \"AUTO\"") == 0);
  mClear();
  CHECK(f->run("SDLOAD") == 0);
  f->key(pc1500::Key::L);
  CHECK(mLoaded());
  CHECK(f->program() == original);
  CHECK(f->run("SDCD \"/\"") == 0);

  // M as before: the header's address, or one given
  mClear();
  CHECK(f->run("SDLOAD M \"M.BIN\"") == 0);
  CHECK(mLoaded());
  CHECK(f->run("SDLOAD M \"M.BIN\",&4500") == 0);
  CHECK(bus.readME0(0x4500) == 1 && bus.readME0(0x4503) == 0x9A);

  // a raw dump that isn't BASIC (SDSAVE M of ROM) loads as M, not over the program
  CHECK(f->run("SDSAVE M \"ROM.BIN\",&C000,&C0FF") == 0);
  CHECK(f->run("SDLOAD \"ROM.BIN\"") == 0);
  CHECK(f->program() == original);

  // BLE: by the server's kind
  f->connect();
  auto& files = f->mock->bleFiles();
  files["MB"] = mFile;
  files["PB"] = original;
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("BLLOAD \"PB\"") == 0);
  CHECK(f->program() == original);
  mClear();
  CHECK(f->run("BLLOAD \"MB\"") == 0);
  CHECK(mLoaded());
  CHECK(f->program() == original);
  // an old server: unknown is BASIC, so M is needed, as before
  f->mock->setBleKindUnknown(true);
  mClear();
  CHECK(f->run("BLLOAD M \"MB\"") == 0);
  CHECK(mLoaded());
  CHECK(f->run("BLLOAD \"PB\"") == 0);
  CHECK(f->program() == original);
  f->mock->setBleKindUnknown(false);
}

// The BLE server's folders (2026-11-13, BLE_PROTOCOL.md "Host folders"):
// BLMKDIR/BLCD/BLPWD/BLLS/BLRMDIR/BLRM/BLCP/BLMV, as their SD twins, on the
// fake server's tree. Names are paths as typed, past 8.3; BLLOAD with no
// name browses the server's directory, and loads the pick by its full name
// even past the listing's 16 characters; a bare BLSAVE saves as the last
// BLLOAD. The fake server's DIR answers hold 60 bytes, so the listing
// takes several pages.
void testBleFolders() {
  auto f = bleFixture("testBleFolders");
  if (!f) return;
  auto& files = f->mock->bleFiles();
  auto& dirs = f->mock->bleDirs();
  auto count = [&]() { return f->m->bus.readME0(0x8000) << 8 | f->m->bus.readME0(0x8001); };
  auto record = [&](int i) { return f->shown(static_cast<uint16_t>(0x8002 + 30 * i)); };

  CHECK(f->run("BLLS") == 40);  // no link yet
  f->connect();
  CHECK(f->typeProgram("10 PRINT 1\n20 END\n"));
  std::vector<uint8_t> original = f->program();

  CHECK(f->run("BLMKDIR \"GAMES\"") == 0);
  CHECK(dirs.count("GAMES") == 1);
  CHECK(f->run("BLMKDIR \"GAMES\"") == 40);  // there already
  CHECK(f->run("BLCD \"GAMES\"") == 0);
  CHECK(f->mock->bleCwd() == "GAMES");
  CHECK(f->run("BLPWD") == 0);
  CHECK(f->shown() == "/GAMES");
  f->key(pc1500::Key::Ent);
  CHECK(f->run("BLCD \"NOPE\"") == 40);

  // past 8.3, relative to the server's current directory
  CHECK(f->run("BLSAVE \"LONGNAME.BASIC\"") == 0);
  CHECK(ce158Program(files["GAMES/LONGNAME.BASIC"]) == original);
  CHECK(f->run("BLCD \"/\"") == 0);
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("BLLOAD \"GAMES/LONGNAME.BASIC\"") == 0);
  CHECK(f->program() == original);
  // a bare BLSAVE: as that file, wherever the current directory is now
  CHECK(f->typeProgram("30 BEEP 1\n"));
  std::vector<uint8_t> changed = f->program();
  CHECK(f->run("BLSAVE") == 0);
  CHECK(f->shown() == "FILE EXISTS. OVERWRITE Y/N");
  f->key(pc1500::Key::Y);
  CHECK(ce158Program(files["GAMES/LONGNAME.BASIC"]) == changed);
  CHECK(files.count("LONGNAME.BASIC") == 0);

  // BLLS: directories first, then files, a page at a time
  for (const char* n : {"Q1", "Q2", "Q3", "Q4", "Q5", "Q6"}) files[n] = {1, 2, 3};
  files["ABCDEFGHIJKLMNOPQRSTU"] = original;  // 21 characters
  CHECK(f->run("BLLS") == 0);
  CHECK(count() == 8);
  CHECK(record(0) == "GAMES                <DIR>");
  CHECK(record(1) == "ABCDEFGHIJKLMNOP        14");
  if (record(1) != "ABCDEFGHIJKLMNOP        14") std::printf("  record 1: [%s]\n", record(1).c_str());
  CHECK(record(7) == "Q6                       3");
  CHECK(f->shown(static_cast<uint16_t>(0x8002 + 30 * 8)) == "8 FILES 32B");
  if (f->shown(static_cast<uint16_t>(0x8002 + 30 * 8)) != "8 FILES 32B")
    std::printf("  summary: [%s]\n", f->shown(static_cast<uint16_t>(0x8002 + 30 * 8)).c_str());
  f->key(pc1500::Key::Cl);

  // BLLOAD's pick, by its full name
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("BLLOAD") == 0);
  f->key(pc1500::Key::Down);
  f->key(pc1500::Key::L);
  CHECK(f->program() == original);

  // BLRM asks; BLCP/BLMV ask before overwriting
  CHECK(f->run("BLRM \"Q1\"") == 0);
  CHECK(f->shown() == "DELETE FILE? Y/N");
  f->key(pc1500::Key::N);
  CHECK(files.count("Q1") == 1);
  CHECK(f->run("BLRM \"Q1\"") == 0);
  f->key(pc1500::Key::Y);
  CHECK(files.count("Q1") == 0);
  CHECK(f->run("BLRM \"Q1\",-Y") == 40);  // gone
  files["Q3"] = {9};
  CHECK(f->run("BLCP \"Q3\",\"Q2\"") == 0);
  CHECK(f->shown() == "FILE EXISTS. OVERWRITE Y/N");
  f->key(pc1500::Key::N);
  CHECK(files["Q2"] == std::vector<uint8_t>({1, 2, 3}));
  CHECK(f->run("BLCP \"Q3\",\"Q2\",-Y") == 0);
  CHECK(files["Q2"] == std::vector<uint8_t>({9}));
  CHECK(f->run("BLMV \"Q2\",\"GAMES\"") == 0);  // into it
  CHECK(files.count("Q2") == 0 && files["GAMES/Q2"] == std::vector<uint8_t>({9}));
  CHECK(f->run("BLMV \"GAMES\",\"OLD\"") == 0);  // a directory renamed
  CHECK(dirs.count("OLD") == 1 && files.count("OLD/Q2") == 1);
  CHECK(f->run("BLRMDIR \"OLD\"") == 40);  // not empty
  CHECK(f->run("BLRM \"OLD/Q2\",-Y") == 0);
  CHECK(f->run("BLRM \"OLD/LONGNAME.BASIC\",-Y") == 0);
  CHECK(f->run("BLRMDIR \"OLD\"") == 0);
  CHECK(dirs.empty());
  CHECK(f->run("BLCD \"..\"") == 40);  // never above the root

  CHECK(f->run("BLDISC") == 0);
  CHECK(f->run("BLPWD") == 40);
}

// BLPRTC, BLPRTP, BLCLP (2026-11-14): PAPER to the server; BLDEBUG is
// MCONF BLDEBUG only.
void testBlePaperAndDebug() {
  auto f = bleFixture("testBlePaperAndDebug");
  if (!f) return;
  CHECK(f->run("BLPRTC") == 40);  // no link yet
  f->connect();
  CHECK(f->run("BLPRTC") == 0);
  CHECK(f->run("BLPRTP") == 0);
  CHECK(f->run("LPRINT \"AB\"") == 0);
  CHECK(!f->mock->blePlotLines().empty());
  CHECK(f->run("BLCLP") == 0);
  CHECK(f->mock->blePlotLines().empty());
  CHECK(f->mock->blePaperOps() == std::vector<uint8_t>({1, 2, 3}));
  CHECK(f->run("BLPRTC 1") == 1);
  f->mock->setBlePeerPrints(false);  // a peer that can't print
  CHECK(f->run("BLPRTP") == 40);
  f->mock->setBlePeerPrints(true);

  CHECK(f->run("MCONF BLDEBUG=1") == 0);  // MCONF only: no BLDEBUG keyword (2026-11-15)
  CHECK(f->mock->configValue(14) == 1);
  CHECK(f->run("MCONF BLDEBUG=0") == 0);
  CHECK(f->mock->configValue(14) == 0);
  CHECK(f->run("BLDISC") == 0);
}

// SDSAVE with no name (2026-09-28): saves as the last BASIC program SDLOAD
// loaded -- where it was loaded from, even after an SDCD -- asking first,
// as that file is there. Nothing loaded yet: ERROR 1, as before.
void testSdsaveBareSavesAsLastLoaded() {
  auto f = bleFixture("testSdsaveBareSavesAsLastLoaded");
  if (!f) return;
  auto onCard = [&](const fs::path& rel) {
    std::ifstream in(f->sdDir / rel, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  CHECK(f->run("SDSAVE") == 1);  // nothing loaded yet
  CHECK(f->typeProgram("10 PRINT 1\n"));
  CHECK(f->run("SDMKDIR \"SUB\"") == 0);
  CHECK(f->run("SDSAVE \"SUB/P.BAS\"") == 0);
  CHECK(f->run("SDCD \"SUB\"") == 0);
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("SDLOAD \"P.BAS\"") == 0);  // relative to SUB
  CHECK(f->run("SDCD \"..\"") == 0);        // and now somewhere else
  CHECK(f->typeProgram("20 PRINT 2\n"));
  std::vector<uint8_t> changed = f->program();
  CHECK(f->run("SDSAVE") == 0);
  CHECK(f->shown() == "FILE EXISTS. OVERWRITE Y/N");
  f->key(pc1500::Key::Y);
  CHECK(ce158Program(onCard("SUB/P.BAS")) == changed);
  CHECK(!fs::exists(f->sdDir / "P.BAS"));

  CHECK(f->typeProgram("30 END\n"));
  CHECK(f->run("SDSAVE") == 0);
  CHECK(f->shown() == "FILE EXISTS. OVERWRITE Y/N");
  f->key(pc1500::Key::N);
  CHECK(ce158Program(onCard("SUB/P.BAS")) == changed);  // N leaves it

  CHECK(f->run("BLSAVE") == 1);  // BLSAVE still needs a name
}

// Peer messaging (2026-09-29, BLE_PROTOCOL.md "Peer messaging"): BLSEND
// sends one message of value chunks, BLRECV takes the oldest into
// variables, and the function BLMSGS counts what's waiting (BLSTAT did,
// until 2026-10-18; it's the link's state now, as WFSTAT). The fake peer
// plays the other PC-1500. Values are checked by BLPRINTing them to it.
void testBleMessaging() {
  auto f = bleFixture("testBleMessaging");
  if (!f) return;
  auto said = [&](const std::string& expr) {  // what BLPRINT expr shows the peer
    f->mock->clearBleText();
    CHECK(f->run("BLPRINT " + expr) == 0);
    std::string t = f->mock->bleText();
    return t.empty() ? t : t.substr(0, t.size() - 1);  // without the CR
  };
  CHECK(f->run("BLSEND 1") == 40);  // no link
  // BLMSGS and BLSTAT are functions, like MEM (2026-09-29).
  CHECK(f->run("S=BLMSGS") == 0);
  CHECK(f->run("L=BLSTAT") == 0);
  f->connect();
  CHECK(said("S") == "-1");  // no link then, nothing waiting
  CHECK(said("L") == "0");   // no link then
  CHECK(said("BLMSGS") == "0");  // evaluated inside another keyword
  CHECK(said("BLSTAT") == "2");  // linked

  // BLSEND: any expressions, as one message of chunks.
  CHECK(f->run("A=5") == 0);
  CHECK(f->run("B$=\"HI\"") == 0);
  CHECK(f->run("BLSEND A*2,B$+\"!\",3") == 0);
  CHECK(f->mock->bleMessagesSent().size() == 1);
  std::vector<uint8_t> msg = f->mock->bleMessagesSent().back();
  CHECK(msg.size() == 9 + 5 + 9);
  if (msg.size() != 23) return;
  CHECK(msg[0] == 'N' && msg[9] == 'S' && msg[10] == 3 && msg[14] == 'N');
  CHECK(std::string(msg.begin() + 11, msg.begin() + 14) == "HI!");

  // BLRECV: back into variables, in order.
  f->mock->bleMessageToUs(msg);
  CHECK(f->run("S=BLMSGS*10+1") == 0);
  CHECK(said("S") == "11");
  // In a running program too (IF ... THEN LET: LET is needed after THEN).
  CHECK(f->typeProgram("10 T=0:IF BLMSGS>0 THEN LET T=BLMSGS+4\n20 END\n"));
  f->key(pc1500::Key::Mode);  // PRO -> RUN mode; RUN in PRO mode is ERROR 26
  CHECK(f->run("RUN") == 0);
  CHECK(said("T") == "5");
  // Alone at the prompt it's shown, as MEM is. The number goes straight
  // to the LCD, which 7BB0H doesn't hold (MEM leaves only its token there
  // too), so only "no error" is checked here.
  CHECK(f->run("BLMSGS") == 0);
  CHECK(f->run("BLRECV X,Y$,Z") == 0);
  CHECK(said("X;Y$;Z") == "10HI!3");
  // Fewer values than variables: the rest become 0 / blank.
  std::vector<uint8_t> number(msg.begin(), msg.begin() + 9), text(msg.begin() + 9, msg.begin() + 14);
  CHECK(f->run("Q$=\"X\"") == 0);
  CHECK(f->run("R=9") == 0);
  f->mock->bleMessageToUs(number);
  CHECK(f->run("BLRECV P,Q$,R") == 0);
  CHECK(said("P;\"/\";Q$;\"/\";R") == "10//0");  // (no | on the PC-1500's keyboard)
  // A string for a number: ERROR 42.
  f->mock->bleMessageToUs(text);
  CHECK(f->run("BLRECV P") == 42);

  // Waiting: a message that only arrives a few polls later...
  f->mock->bleMessageToUs(number, 5);
  CHECK(f->run("BLRECV V") == 0);
  CHECK(said("V") == "10");
  // ...#0 with nothing waiting leaves the variable alone...
  CHECK(f->run("V=7") == 0);
  CHECK(f->run("BLRECV #0,V") == 0);
  CHECK(said("V") == "7");
  // ...and with nothing coming, BLRECV waits until BREAK, and leaves it too.
  CHECK(f->runThenBreak("BLRECV V") == 0);
  CHECK(said("V") == "7");

  // The peer's inbox is full: BLSEND waits and gets through, or BREAK.
  f->mock->setBlePeerInboxFullFor(3);
  CHECK(f->run("BLSEND 1") == 0);
  CHECK(f->mock->bleMessagesSent().size() == 2);
  f->mock->setBlePeerInboxFullFor(1000000000);
  CHECK(f->runThenBreak("BLSEND 1") == 0);
  CHECK(f->mock->bleMessagesSent().size() == 2);
  f->mock->setBlePeerInboxFullFor(0);

  int bare = f->run("BLSEND");
  CHECK(bare == 1);
  if (bare != 1) {
    std::printf("  bare BLSEND: ERL %d, sent %zu; DISP_BUFFER:", bare, f->mock->bleMessagesSent().size());
    for (uint16_t a = 0x7BB0; a < 0x7BC0; a++) std::printf(" %02X", f->m->bus.readME0(a));
    std::printf("\n");
  }
  CHECK(f->run("BLRECV") == 1);
  // Too long for one message (27 numbers x 9 bytes > 240): ERROR 40.
  std::string many = "BLSEND A";
  for (int i = 1; i < 27; i++) many += ",A";
  CHECK(f->run(many) == 40);
  CHECK(f->mock->bleMessagesSent().size() == 2);
}

// SDEOF(n) (2026-09-30): a function of one argument (code E170, ABS's low
// byte), evaluated by BASIC before the call -- 1 once channel n has nothing
// left for SDINPUT#, so a read loop can stop at the end of the file. Values
// are checked by BLPRINTing them to the fake peer.
void testSdeofEndsReadLoop() {
  auto f = bleFixture("testSdeofEndsReadLoop");
  if (!f) return;
  auto said = [&](const std::string& expr) {
    f->mock->clearBleText();
    CHECK(f->run("BLPRINT " + expr) == 0);
    std::string t = f->mock->bleText();
    return t.empty() ? t : t.substr(0, t.size() - 1);
  };
  f->connect();
  CHECK(f->run("SDOPEN \"D.DAT\" FOR W AS 1") == 0);
  CHECK(f->run("SDPRINT #1,10,20,30") == 0);
  CHECK(said("SDEOF(1)") == "0");  // inside another keyword
  CHECK(f->run("C=1") == 0);
  CHECK(f->run("E=SDEOF(C)+5") == 0);  // an expression argument, in an expression
  if (said("E") != "5") {
    CHECK(false);
    return;  // a broken SDEOF would make the read loop below endless
  }

  CHECK(f->typeProgram("10 N=0:S=0\n20 IF SDEOF(1) THEN 50\n30 SDINPUT #1,X\n40 N=N+1:S=S+X:GOTO 20\n50 END\n"));
  f->key(pc1500::Key::Mode);  // PRO -> RUN mode
  CHECK(f->run("RUN") == 0);
  CHECK(said("N;\"/\";S") == "3/60");  // read all three, then stopped
  CHECK(said("SDEOF(1)") == "1");

  // Errors come back through UH, as the evaluator expects.
  CHECK(f->run("E=SDEOF(2)") == 40);  // not open
  CHECK(f->run("E=SDEOF(17)") == 1);  // not a channel
  CHECK(f->run("E=SDEOF(0)") == 1);
  CHECK(f->run("SDCLOSE ALL") == 0);
}

// SDOPEN's modes (2026-10-30): read-only by default, the file must exist;
// FOR W creates it if needed and keeps an existing one's contents; FOR R
// is the default spelled out.
void testSdopenModes() {
  auto f = bleFixture("testSdopenModes");
  if (!f) return;
  auto said = [&](const std::string& expr) {
    f->mock->clearBleText();
    CHECK(f->run("BLPRINT " + expr) == 0);
    std::string t = f->mock->bleText();
    return t.empty() ? t : t.substr(0, t.size() - 1);
  };
  f->connect();

  CHECK(f->run("SDOPEN \"NOPE.SDF\" AS 1") == 40);  // not there, not created
  CHECK(!fs::exists(f->sdDir / "NOPE.SDF"));

  CHECK(f->run("SDOPEN \"M.SDF\" FOR W AS 1") == 0);  // created
  CHECK(f->run("SDPRINT #1,10,20") == 0);
  CHECK(f->run("SDCLOSE 1") == 0);

  CHECK(f->run("SDOPEN \"M.SDF\" AS 2") == 0);
  CHECK(f->run("SDPRINT #2,30") == 40);  // read-only
  CHECK(f->run("SDCLOSE 2") == 0);

  CHECK(f->run("SDOPEN \"M.SDF\" FOR W AS 3") == 0);  // kept, not truncated
  CHECK(f->run("SDPRINT #3,30") == 0);
  CHECK(f->run("SDCLOSE 3") == 0);

  CHECK(f->run("SDOPEN \"M.SDF\" FOR R AS 1") == 0);
  CHECK(f->run("SDINPUT #1,A,B,C") == 0);
  CHECK(said("A+B+C") == "60");
  CHECK(f->run("SDCLOSE ALL") == 0);

  CHECK(f->run("F$=\"M.SDF\"") == 0);  // the comma form, for an expression name
  CHECK(f->run("SDOPEN F$ FOR W,1") == 0);
  CHECK(f->run("SDPRINT #1,40") == 0);
  CHECK(f->run("SDCLOSE ALL") == 0);
}

// SDREAD/SDWRITE (2026-10-29): raw bytes between RAM and a channel's file
// at a byte position, 1K per round trip; SDLOF/SDPOS give the size and the
// position. Values are checked by BLPRINTing them, as SDEOF's.
void testSdreadSdwriteRawBytes() {
  auto f = bleFixture("testSdreadSdwriteRawBytes");
  if (!f) return;
  auto said = [&](const std::string& expr) {
    f->mock->clearBleText();
    CHECK(f->run("BLPRINT " + expr) == 0);
    std::string t = f->mock->bleText();
    return t.empty() ? t : t.substr(0, t.size() - 1);
  };
  auto poke = [&](uint16_t at, const std::vector<uint8_t>& bytes) {
    for (size_t i = 0; i < bytes.size(); i++) f->m->bus.writeME0(static_cast<uint16_t>(at + i), bytes[i]);
  };
  auto peek = [&](uint16_t at, size_t n) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; i++) v[i] = f->m->bus.readME0(static_cast<uint16_t>(at + i));
    return v;
  };
  f->connect();

  // 2000 bytes, zeros among them, in two chunks each way.
  std::vector<uint8_t> data(2000);
  for (size_t i = 0; i < data.size(); i++) data[i] = static_cast<uint8_t>(i % 5 == 0 ? 0 : i * 7 + 3);
  poke(0x3000, data);
  CHECK(f->run("SDOPEN \"RAW.BIN\" FOR W AS 1") == 0);
  CHECK(f->run("SDWRITE 1,&3000,2000") == 0);
  CHECK(readFile((f->sdDir / "RAW.BIN").string()) == data);
  CHECK(said("SDPOS(1)") == "2000");
  CHECK(said("SDLOF(1)") == "2000");
  CHECK(f->run("SDREAD #1,&1000,2000,0") == 0);
  CHECK(peek(0x1000, 2000) == data);
  CHECK(said("SDPOS(1)") == "2000");

  // Over the middle, at a position given by expressions; the size stays.
  poke(0x3000, {0xAA, 0xBB, 0xCC, 0xDD});
  CHECK(f->run("A=12288") == 0);
  CHECK(f->run("P=10") == 0);
  CHECK(f->run("SDWRITE 1,A,4,P") == 0);
  std::vector<uint8_t> expect = data;
  for (int i = 0; i < 4; i++) expect[10 + i] = static_cast<uint8_t>(0xAA + 0x11 * i);
  CHECK(readFile((f->sdDir / "RAW.BIN").string()) == expect);
  CHECK(said("SDPOS(1)") == "14");
  CHECK(said("SDLOF(1)") == "2000");

  // Past the end and past 64K: the file grows, the gap is zeros.
  CHECK(f->run("SDWRITE 1,&3000,4,70000") == 0);
  CHECK(said("SDLOF(1)") == "70004");
  CHECK(said("SDPOS(1)") == "70004");
  std::vector<uint8_t> grown = readFile((f->sdDir / "RAW.BIN").string());
  CHECK(grown.size() == 70004);
  if (grown.size() == 70004) {
    CHECK(grown[2000] == 0 && grown[69999] == 0);
    CHECK(grown[70000] == 0xAA && grown[70003] == 0xDD);
  }

  // A read that runs off the end stops there; the RAM past it is untouched.
  poke(0x1000, std::vector<uint8_t>(16, 0x55));
  CHECK(f->run("SDREAD 1,&1000,16,70000") == 0);
  std::vector<uint8_t> tail = {0xAA, 0xBB, 0xCC, 0xDD};
  tail.resize(16, 0x55);
  CHECK(peek(0x1000, 16) == tail);
  CHECK(said("SDPOS(1)") == "70004");
  CHECK(f->run("SDREAD 1,&1000,16") == 0);  // at the end: nothing, no error
  CHECK(peek(0x1000, 16) == tail);

  // Errors.
  CHECK(f->run("SDREAD 2,&1000,16") == 40);   // not open
  CHECK(f->run("E=SDLOF(2)") == 40);
  CHECK(f->run("E=SDPOS(17)") == 1);         // not a channel
  CHECK(f->run("SDREAD 1,&8000,16") == 1);    // the module's own window
  CHECK(f->run("SDWRITE 1,&7FF8,16") == 1);   // runs into it
  CHECK(f->run("SDREAD 1,&FFF0,32") == 1);    // past FFFFH
  CHECK(f->run("SDREAD 1,&1000") == 1);
  CHECK(f->run("SDCLOSE ALL") == 0);
}

// The same READ_BYTES from machine code, as the Z-machine interpreter will
// use it: wake the MCU, send the command, copy the bytes out of the window,
// send DONE. Assembled with sdaslh5801 (routine at 3800H):
//   ldi a,FFH / sta (87FFH) / W1: lda (87FFH) / cpi a,05H / bzr W1   (WAKE until AWAKE)
//   ldi a,FEH / sta (87FFH) / W2: lda (87FFH) / cpi a,04H / bzr W2   (READY until READY)
//   [01][00 00 00 02][00 10] -> 8000H; ldi a,3CH / sta (87FFH)
//   W3: lda (87FFH) / cpi a,01H / bzs W3 / sta (3910H)
//   X=8000H, Y=3900H, UL=10H; C1: tin / dec ul / bzr C1
//   ldi a,2CH / sta (87FFH) / W4: lda (87FFH) / cpi a,01H / bzs W4 / rtn
void testSdReadBytesFromMachineCode() {
  auto f = bleFixture("testSdReadBytesFromMachineCode");
  if (!f) return;
  static const uint8_t kRoutine[] = {
      0xB5, 0xFF, 0xAE, 0x87, 0xFF, 0xA5, 0x87, 0xFF, 0xB7, 0x05, 0x99, 0x07, 0xB5, 0xFE, 0xAE, 0x87, 0xFF,
      0xA5, 0x87, 0xFF, 0xB7, 0x04, 0x99, 0x07, 0xB5, 0x01, 0xAE, 0x80, 0x00, 0xB5, 0x00, 0xAE, 0x80, 0x01,
      0xAE, 0x80, 0x02, 0xAE, 0x80, 0x03, 0xB5, 0x02, 0xAE, 0x80, 0x04, 0xB5, 0x00, 0xAE, 0x80, 0x05, 0xB5,
      0x10, 0xAE, 0x80, 0x06, 0xB5, 0x3C, 0xAE, 0x87, 0xFF, 0xA5, 0x87, 0xFF, 0xB7, 0x01, 0x9B, 0x07, 0xAE,
      0x39, 0x10, 0x48, 0x80, 0x4A, 0x00, 0x58, 0x39, 0x5A, 0x00, 0x6A, 0x10, 0xF5, 0x62, 0x99, 0x04, 0xB5,
      0x2C, 0xAE, 0x87, 0xFF, 0xA5, 0x87, 0xFF, 0xB7, 0x01, 0x9B, 0x07, 0x9A,
  };
  for (size_t i = 0; i < sizeof kRoutine; i++)
    f->m->bus.writeME0(static_cast<uint16_t>(0x3800 + i), kRoutine[i]);
  std::vector<uint8_t> data(64);
  for (size_t i = 0; i < data.size(); i++) data[i] = static_cast<uint8_t>(0xF0 - i);
  {
    std::ofstream out(f->sdDir / "STORY.DAT", std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  }
  CHECK(f->run("SDOPEN \"STORY.DAT\" AS 1") == 0);
  CHECK(f->run("CALL &3800", 5'000'000) == 0);
  CHECK(f->m->bus.readME0(0x3910) == 0x02);  // SUCCESS
  bool same = true;
  for (int i = 0; i < 16; i++) same = same && f->m->bus.readME0(static_cast<uint16_t>(0x3900 + i)) == data[2 + i];
  CHECK(same);
  CHECK(f->run("SDCLOSE ALL") == 0);
}

// ZIP/1500 (2026-10-29, PC1500-PSOC5 zmachine/DESIGN.md): the LH5801
// Z-machine plays a story off the card. SDLOAD M "ZIP" loads it and calls
// it; it pages the story in with SD_READ_BYTES and talks to the console
// (EXP_COMMAND_ZTERM, the firmware's zterm.c) for its text and every key.
// The transcript is checked against zmachine/tools/zref.py's, made with
// the same seed: zmachine/tests/<story>.txt from <story>.cmd.
// ZTRACE=<file> writes the Z address of every instruction, as zref.py
// --trace does, to find where the two part.
static const char* kZipDir = "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/zmachine";

// `ms` of emulated time at BASIC's prompt (or a key wait): also what a
// key needs after a long operation, which KEYSCAN_WAIT would otherwise
// take as the last key still held.
static void idleMs(BleFixture& f, int ms) {
  long cycles = 1300L * ms;
  for (long c = 0; c < cycles; c += kCyclesPerFrame) runKeyAction(*f.m, pc1500::Key::Cl, false, 1);
}

// STAGE RAM, then the dongle's sleep model (ExpansionMock::
// setSleepEmulation()) with MCONF POWMANDELAY = powmanDelay.
static void sleepOn(BleFixture& f, uint16_t powmanDelay) {
  CHECK(f.run("STAGE RAM", 200'000'000) == 0);
  idleMs(f, 100);
  f.key(pc1500::Key::Ent);  // "STAGE: OK", then DONE
  CHECK(f.mock->romStagedVerified());
  f.mock->setConfigValue(pc1500::ExpansionMock::kConfigPowmanDelay, powmanDelay);
  f.mock->setSleepEmulation(true);
}

// Keywords across the sleep model's sleeps (2026-10-30): each one finds the
// dongle asleep, wakes it with EC_WAKE and runs; SDOPEN's channel and its
// read cursor survive POWMAN's reboot; a missed wake is ERROR 1 (EC_WAKE's
// own timeout) and the next keyword wakes it again. For DORMANT, POWMAN,
// and DORMANT that turns into POWMAN after a second.
void testSleepKeywordsWake() {
  for (uint16_t delay : {static_cast<uint16_t>(0xFFFF), static_cast<uint16_t>(0), static_cast<uint16_t>(1)}) {
    auto f = bleFixture("testSleepKeywordsWake", 0x4000, 0x2800, true);
    if (!f) return;
    sleepOn(*f, delay);
    idleMs(*f, delay == 1 ? 1500 : 200);
    CHECK(f->mock->asleepNow());
    int powman0 = f->mock->powmanCount();
    if (delay != 0xFFFF) CHECK(powman0 >= 1);
    else CHECK(powman0 == 0);

    for (int i = 0; i < 3; i++) {
      int wakes = f->mock->wakeCount();
      CHECK(f->run("MLOGMSG \"HI\"") == 0);
      CHECK(f->mock->lastUserLogMessage() == "HI");
      CHECK(f->mock->wakeCount() == wakes + 1);
      idleMs(*f, delay == 1 ? 1500 : 200);
      CHECK(f->mock->asleepNow());
    }

    CHECK(f->run("SDOPEN \"S.SDF\" FOR W AS 1") == 0);
    idleMs(*f, 200);
    CHECK(f->run("A=7") == 0);
    CHECK(f->run("SDPRINT #1,A") == 0);
    idleMs(*f, 200);
    CHECK(f->run("A=8") == 0);
    CHECK(f->run("SDPRINT #1,A") == 0);
    CHECK(f->run("SDOPEN \"S.SDF\" AS 2") == 0);
    CHECK(f->run("SDINPUT #2,A") == 0);
    idleMs(*f, delay == 1 ? 1500 : 200);
    CHECK(f->run("SDINPUT #2,B") == 0);  // after a sleep: the next value
    CHECK(f->run("C=A*10+B") == 0);
    CHECK(f->m->bus.readME0(0x7910) == 0x01 && f->m->bus.readME0(0x7912) == 0x78);  // C = 78
    CHECK(f->run("SDCLOSE ALL") == 0);

    idleMs(*f, 200);
    f->mock->missWakes(1);
    CHECK(f->run("MLOGMSG \"AGAIN\"", 20'000'000) == 0);  // the wake missed: EC_WAKE's next write wakes it
    CHECK(f->mock->lastUserLogMessage() == "AGAIN");
    idleMs(*f, delay == 1 ? 1500 : 200);
    f->mock->missWakes(1000);
    CHECK(f->run("MLOGMSG \"LOST\"", 20'000'000) == 1);  // every write's wake missed: EC_WAKE gives up
    f->mock->missWakes(0);
    idleMs(*f, 100);
    CHECK(f->run("MLOGMSG \"BACK\"") == 0);
    CHECK(f->mock->lastUserLogMessage() == "BACK");
  }
}

struct ZipGame {
  std::unique_ptr<BleFixture> f;
  uint16_t mloop = 0, spage = 0, rdpage = 0, waitFrom = 0, waitTo = 0;
  FILE* trace = nullptr;
  long instructions = 0;
  // ZSTATS: per command, the turn's LH5801 cycles, Z instructions and page
  // reads (from ENTER to the next prompt).
  bool stats = false;
  long long cycles = 0, zops = 0, pages = 0, waited = 0;  // waited: polling the MCU
  // ZPROF=<file>: the cycles spent at each LH5801 address, over the game.
  std::vector<long long> profile;

  ~ZipGame() {
    if (trace) std::fclose(trace);
    if (const char* name = std::getenv("ZPROF")) {
      if (FILE* out = std::fopen(name, "w")) {
        for (size_t a = 0; a < profile.size(); a++)
          if (profile[a]) std::fprintf(out, "%04zx %lld\n", a, profile[a]);
        std::fclose(out);
      }
    }
  }
  // One LH5801 instruction, traced at the top of the instruction loop.
  void step() {
    if (trace && f->m->cpu.p() == mloop) {
      uint32_t zpc = (static_cast<uint32_t>(f->m->bus.readME0(spage)) << 16) |
                     (static_cast<uint32_t>(f->m->bus.readME0(static_cast<uint16_t>(spage + 1))) << 8) |
                     (f->m->cpu.y() & 0xFF);
      std::fprintf(trace, "%05x %02x\n", zpc, f->m->bus.readME0(f->m->cpu.y()));
    }
    uint16_t p = f->m->cpu.p();
    zops += p == mloop;
    pages += p == rdpage;
    int c = f->m->cpu.step();  // (stepOne, counting the cycles)
    int used = (c > 0) ? c : 1;
    cycles += used;
    if (p >= waitFrom && p < waitTo) waited += used;
    if (!profile.empty()) profile[p] += used;
    f->m->cyclesSinceTimerTick += used;
    f->m->bus.advanceCycles(used);
    while (f->m->cyclesSinceTimerTick >= kCyclesPerTimerTick) {
      f->m->cpu.tickTimer();
      f->m->cyclesSinceTimerTick -= kCyclesPerTimerTick;
    }
    instructions++;
  }
  // A key down or up, then `frames` frames run (runKeyAction, traced).
  void keyAction(pc1500::Key key, bool pressed, int frames) {
    f->m->bus.setKeyState(key, pressed);
    for (int i = 0; i < frames; i++)
      for (int c = 0; c < kCyclesPerFrame; c++) step();
  }
  void tap(pc1500::Key key) {
    keyAction(key, true, pc1500::basic::kTapFrames);
    keyAction(key, false, pc1500::basic::kIdleFrames);
  }
  void type(const std::string& text) {
    for (char c : text) {
      std::deque<pc1500::basic::QueuedKeyAction> actions;
      if (!pc1500::basic::charToTapActions(c, &actions)) continue;
      for (const auto& a : actions) keyAction(a.key, a.pressed, a.framesToWait);
    }
  }
  // Runs until the interpreter waits for a key (BASIC's idle HLT, which
  // KEYSCAN_WAIT shares), at most `budget` LH5801 instructions.
  bool settle(long budget = 400'000'000) {
    for (long i = 0; i < budget; i++) {
      if (f->m->cpu.p() == kIdleAddr && f->m->cpu.halted()) return true;
      step();
    }
    return false;
  }
  // A command, as typed: the keys, then ENTER. (An empty one is ENTER
  // twice: the view starts at the turn's first line, and ENTER there only
  // goes down to the prompt.)
  bool command(const std::string& line) {
    // KEYSCAN_WAIT takes the last key (the ENTER before this turn) as held
    // until it has scanned no key a few times, and it scans only while it
    // runs: a key the moment the prompt is up would be lost. A person
    // can't be that quick.
    keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
    for (size_t i = 0; i < line.size(); i++) {
      if (line.compare(i, 6, "{LEFT}") == 0) {  // the console's backspace
        tap(pc1500::Key::Left);
        i += 5;
      } else if (line.compare(i, 4, "{CL}") == 0) {  // CL: e.g. a file prompt's name gone
        tap(pc1500::Key::Cl);
        i += 3;
      } else {
        type(std::string(1, line[i]));
      }
      if (!settle()) return false;
    }
    if (line.empty()) {
      tap(pc1500::Key::Ent);
      if (!settle()) return false;
    }
    tap(pc1500::Key::Ent);
    long long c0 = cycles, z0 = zops, p0 = pages, w0 = waited;
    bool ok = settle();
    if (stats) {
      long long work = (cycles - c0) - (waited - w0);
      std::printf("    %-16s %8lld cycles (%.2f s at 1.3 MHz) not waiting on the MCU, %5lld Z ops, %3lld pages\n",
                  line.c_str(), work, work / 1.3e6, zops - z0, pages - p0);
    }
    return ok;
  }
  std::string transcript() {
    std::string t = f->mock->ztermTranscript();
    std::replace(t.begin(), t.end(), '\r', '\n');
    return t;
  }
};

static void sleepOn(BleFixture& f, uint16_t powmanDelay);

// Copies the interpreter and `story` to the card and starts the game:
// SDLOAD M "ZIP", ZORK1.Z3 at its GAME FILE prompt. It's waiting for its
// first command. With
// sleep >= 0: STAGE RAM first and the dongle's sleep model on, POWMANDELAY
// = sleep (0xFFFF: DORMANT only). setup: at BASIC first (e.g. BLCON).
static std::unique_ptr<ZipGame> zipStart(const char* testName, const std::string& story, int sleep = -1,
                                         const std::function<void(BleFixture&)>& setup = nullptr) {
  auto g = std::make_unique<ZipGame>();
  g->f = bleFixture(testName, 0x4000, 0x2800, sleep >= 0);
  if (!g->f) return nullptr;
  if (sleep >= 0) sleepOn(*g->f, static_cast<uint16_t>(sleep));
  if (setup) setup(*g->f);
  fs::path zip = fs::path(kZipDir) / "ZIP";
  fs::path src = fs::path(kZipDir) / "tests" / story;
  if (!fs::exists(zip) || !fs::exists(src)) {
    std::printf("SKIP: %s -- build zmachine/ZIP (build.ps1) and put %s in zmachine/tests\n", testName,
                story.c_str());
    return nullptr;
  }
  fs::copy_file(zip, g->f->sdDir / "ZIP", fs::copy_options::overwrite_existing);
  fs::copy_file(src, g->f->sdDir / "ZORK1.Z3", fs::copy_options::overwrite_existing);
  std::vector<uint8_t> m = readFile((g->f->sdDir / "ZIP").string());
  uint16_t org = static_cast<uint16_t>(m[0] << 8 | m[1]);
  g->mloop = static_cast<uint16_t>(m[4 + 4] << 8 | m[4 + 5]);
  g->spage = static_cast<uint16_t>(m[4 + 6] << 8 | m[4 + 7]);
  g->rdpage = static_cast<uint16_t>(m[4 + 8] << 8 | m[4 + 9]);
  g->waitFrom = static_cast<uint16_t>(m[4 + 10] << 8 | m[4 + 11]);
  g->waitTo = static_cast<uint16_t>(m[4 + 12] << 8 | m[4 + 13]);
  g->stats = std::getenv("ZSTATS") != nullptr;
  if (std::getenv("ZPROF")) g->profile.assign(0x10000, 0);
  (void)org;
  if (const char* t = std::getenv("ZTRACE")) g->trace = std::fopen(t, "w");
  g->f->m->bus.writeME0(kErlAbs, 0);
  g->tap(pc1500::Key::Cl);
  g->type("SDLOAD M \"ZIP\"");
  g->tap(pc1500::Key::Ent);
  CHECK(g->settle());
  CHECK(g->command("ZORK1.Z3"));  // GAME FILE: ZIP opens the story itself (2026-11-02)
  return g;
}

static std::string readText(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
  return s;
}

// Plays zmachine/tests/<name>.cmd and compares with <name>.txt. With
// powmanAfter > 0, a POWMAN sleep and wake after that many commands: the
// story is reopened under the interpreter and the game goes on. With quits,
// the script ends with the game's QUIT: ENTER leaves the last text, and
// BASIC is back.
static void zipPlay(const char* testName, const std::string& name, const std::string& storyFile,
                    int powmanAfter = 0, bool quits = false, int sleep = -1) {
  auto g = zipStart(testName, storyFile, sleep);
  if (!g) return;
  fs::path dir = fs::path(kZipDir) / "tests";
  std::ifstream cmds(dir / (name + ".cmd"));
  std::string line;
  int done = 0;
  while (std::getline(cmds, line)) {
    if (powmanAfter > 0 && done++ == powmanAfter) g->f->mock->simulatePowmanWake();
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::string up = line;
    for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (!g->command(up)) {
      std::printf("  %s: no prompt after \"%s\"\n", testName, line.c_str());
      CHECK(false);
      break;
    }
  }
  if (quits) {
    g->tap(pc1500::Key::Ent);
    CHECK(g->settle());
    CHECK(g->f->run("A=5") == 0);
    CHECK(g->f->m->bus.readME0(0x7900) == 0x00 && g->f->m->bus.readME0(0x7902) == 0x50);  // A = 5
  }
  std::string got = g->transcript();
  std::string want = readText(dir / (name + ".txt"));
  if (got != want) {
    size_t at = 0;
    while (at < got.size() && at < want.size() && got[at] == want[at]) at++;
    std::printf("  %s: transcripts part at %zu:\n  got:  \"%s\"\n  want: \"%s\"\n", testName, at,
                got.substr(at > 40 ? at - 40 : 0, 120).c_str(), want.substr(at > 40 ? at - 40 : 0, 120).c_str());
    std::ofstream(dir / (name + ".got.txt"), std::ios::binary) << got;
  }
  CHECK(got == want);
  std::printf("  %s: %ld LH5801 instructions", testName, g->instructions);
  if (sleep >= 0)
    std::printf(", %d sleeps (%d POWMAN), %d wakes", g->f->mock->sleepCount(), g->f->mock->powmanCount(),
                g->f->mock->wakeCount());
  std::printf("\n");
}

void testZipZiptest() { zipPlay("testZipZiptest", "ziptest", "ziptest.z3"); }
void testZipZork1() { zipPlay("testZipZork1", "zork1", "zork1.z3", 20, true); }
// The same games with the dongle sleeping between commands (2026-10-30):
// DORMANT only, straight to POWMAN, and the Zork run as on the hardware.
void testZipZiptestDormant() { zipPlay("testZipZiptestDormant", "ziptest", "ziptest.z3", 0, false, 0xFFFF); }
void testZipZiptestPowman() { zipPlay("testZipZiptestPowman", "ziptest", "ziptest.z3", 0, false, 0); }
void testZipZork1Powman() { zipPlay("testZipZork1Powman", "zork1", "zork1.z3", 0, true, 0); }

// Typing in ZIP (2026-11-01: slow on the dongle, SLEEPWAIT 1000 and
// POWMANDELAY 10). One key at a time, at a typist's pace, as on the
// hardware: the time from the key going down to each step of KEYLOOP --
// KEYSCAN_WAIT handing it over, the wake, KEY sent, the LCD line drawn,
// DONE -- in ms of LH5801 time. Measures; checks only that the keys land.
static uint16_t zipLabel(const std::string& text) {  // its address, from zip.rst
  std::ifstream in(fs::path(kZipDir) / "zip.rst");
  std::string line;
  while (std::getline(in, line)) {
    size_t at = line.find(text);
    if (at == std::string::npos || line.size() < 7) continue;
    unsigned a = 0;
    if (std::sscanf(line.c_str(), " %4x", &a) == 1) return static_cast<uint16_t>(a);
  }
  return 0;
}

// ZIP/1500's console, milestone 2 (2026-11-01, zterm.c): F1 shows the
// status lines -- the location, then the score and moves -- and back; any
// other key there only goes back. F2 is the settings menu: word wrap, kept
// in the FL store as ZWRAP. With wrap off a line is up to 80 characters and < and >
// move along it while reading; turning it back on rewraps the scrollback.
void testZipConsoleKeys() {
  auto g = zipStart("testZipConsoleKeys", "zork1.z3");
  if (!g) return;
  pc1500::ExpansionMock& mock = *g->f->mock;
  auto lcd = [&]() {  // the line ZIP drew: the KEY answer at 8001H
    std::string t;
    for (uint16_t a = 0x8001; a < 0x8001 + 26; a++) t += static_cast<char>(g->f->m->bus.readME0(a));
    return t;
  };
  auto press = [&](pc1500::Key k) {
    g->tap(k);
    CHECK(g->settle());
    return lcd();
  };
  auto starts = [](const std::string& t, const std::string& with) { return t.compare(0, with.size(), with) == 0; };
  g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);

  // F1: the location, the score and moves, the text again.
  std::string text = lcd();
  CHECK(starts(press(pc1500::Key::F1), "West of House"));
  CHECK(starts(lcd(), "West of House"));
  CHECK(starts(press(pc1500::Key::F1), "Score: 0  Moves: 0"));
  CHECK(press(pc1500::Key::F1) == text);
  // Another key on a status line only goes back to the text.
  press(pc1500::Key::F1);
  CHECK(press(pc1500::Key::X) == text);

  // F2: the menu; ENTER turns word wrap off (ZWRAP 0); F2 leaves.
  CHECK(starts(press(pc1500::Key::F2), "Word wrap: on"));
  CHECK(starts(press(pc1500::Key::Ent), "Word wrap: off"));
  CHECK(!mock.flFlag("ZWRAP", true));
  press(pc1500::Key::F2);

  // Wrap off: the opening's long line is one line (to 80); > and < move along it.
  const std::string longLine =
      "You are standing in an open field west of a white house, with a boarded front door.";
  std::string shown = lcd();
  for (int i = 0; i < 20 && !starts(shown, "You are standing"); i++) shown = press(pc1500::Key::Down);
  CHECK(starts(shown, "You are standing in an ope"));
  CHECK(press(pc1500::Key::Right) == longLine.substr(13, 26));
  CHECK(press(pc1500::Key::Right) == longLine.substr(26, 26));
  CHECK(press(pc1500::Key::Left) == longLine.substr(13, 26));
  CHECK(press(pc1500::Key::Left) == longLine.substr(0, 26));
  std::printf("  wrap off: \"%s\"\n", lcd().c_str());

  // Wrap on again: the same line, now 26 wide.
  press(pc1500::Key::F2);
  CHECK(starts(press(pc1500::Key::Right), "Word wrap: on"));
  CHECK(mock.flFlag("ZWRAP", false));
  CHECK(starts(press(pc1500::Key::Cl), "You are standing in an  "));

  // And the game goes on.
  CHECK(g->command("OPEN MAILBOX"));
  CHECK(g->transcript().find("Opening the small mailbox reveals a leaflet.") != std::string::npos);
}

// SAVE and RESTORE (milestone 3, 2026-11-01): the console's file prompt,
// the story's name with .SAV ready to take with ENTER; the save file (ZS1:
// a 22-byte header, the Z-stack, dynamic memory) on the card; RESTORE back
// to it. A missing file, another story's save or no name at all: Failed.,
// and the game goes on.
void testZipSaveRestore() {
  auto g = zipStart("testZipSaveRestore", "zork1.z3");
  if (!g) return;
  auto lcd = [&]() {
    std::string t;
    for (uint16_t a = 0x8001; a < 0x8001 + 26; a++) t += static_cast<char>(g->f->m->bus.readME0(a));
    return t;
  };
  auto has = [&](const std::string& text) { return g->transcript().find(text) != std::string::npos; };
  CHECK(g->command("OPEN MAILBOX"));
  CHECK(g->command("SAVE"));  // to the file prompt
  CHECK(lcd().compare(0, 19, "Save as: ZORK1.SAV_") == 0);
  g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);  // the command's ENTER let go first
  g->tap(pc1500::Key::Ent);
  CHECK(g->settle());
  CHECK(has("Save as: ZORK1.SAV\nOk.\n"));
  fs::path save = g->f->sdDir / "ZORK1.SAV";
  CHECK(fs::exists(save));
  uintmax_t size = fs::exists(save) ? fs::file_size(save) : 0;
  std::printf("  ZORK1.SAV: %ju bytes\n", size);
  CHECK(size > 22 + 11282 && size < 22 + 11282 + 1024);  // Zork's dynamic memory is 2C12H bytes

  CHECK(g->command("TAKE LEAFLET"));
  CHECK(has("Taken."));
  CHECK(g->command("RESTORE"));
  CHECK(lcd().compare(0, 24, "Restore from: ZORK1.SAV_") == 0);
  g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);  // the command's ENTER let go first
  g->tap(pc1500::Key::Ent);
  CHECK(g->settle());
  CHECK(has("Restore from: ZORK1.SAV\nOk.\n"));
  CHECK(g->command("INVENTORY"));  // the leaflet back in the mailbox
  CHECK(has(">INVENTORY\nYou are empty-handed."));

  // No such file; another story's save; no name: Failed. each, and on.
  CHECK(g->command("RESTORE"));
  CHECK(g->command("{CL}NOSUCH.SAV"));
  CHECK(has("Restore from: NOSUCH.SAV\nFailed."));
  {
    std::ofstream bad(g->f->sdDir / "OTHER.SAV", std::ios::binary);
    const char hdr[22] = {'Z', 'S', '1', 0, 1, '8', '8', '0', '4', '2', '9'};
    bad.write(hdr, sizeof hdr);
    bad << std::string(12000, '\0');
  }
  CHECK(g->command("RESTORE"));
  CHECK(g->command("{CL}OTHER.SAV"));
  CHECK(has("Restore from: OTHER.SAV\nFailed."));
  CHECK(g->command("SAVE"));
  CHECK(g->command("{CL}"));
  CHECK(has("Save as: \nFailed."));
  CHECK(g->command("LOOK"));
  CHECK(has(">LOOK\nWest of House"));
  if (!has(">LOOK\nWest of House")) {
    std::string t = g->transcript();
    std::printf("  ...%s\n", t.substr(t.size() > 400 ? t.size() - 400 : 0).c_str());
  }
}

// ZIP's GAME FILE prompt (2026-11-02): the last game ready (the FL store's
// ZIPGAME, a full path) -- ENTER takes it, F1 browses the directory (L
// picks, as in SDLOAD's browser), CL and typing edit it; a name that isn't there says so and asks
// again; BREAK leaves.
void testZipGamePrompt() {
  auto g = zipStart("testZipGamePrompt", "zork1.z3");
  if (!g) return;
  auto has = [&](const std::string& text) { return g->transcript().find(text) != std::string::npos; };
  auto lcd = [&]() {  // the console's line, as KEY answered it
    std::string t;
    for (uint16_t a = 0x8001; a < 0x8001 + 26; a++) t += static_cast<char>(g->f->m->bus.readME0(a));
    return t.substr(0, t.find_last_not_of(' ') + 1);
  };
  auto brk = [&]() {  // BREAK is the ON key
    g->f->m->cpu.pressOnKey();
    g->f->m->bus.ioPort().setOnKeyLine(true);
    g->f->m->cpu.requestMI();
    g->f->m->bus.ioPort().setOnKeyLine(false);
    CHECK(waitForIdle(*g->f->m, 20'000'000));
  };
  auto toBasic = [&]() {
    g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
    brk();
  };
  auto zip = [&]() {  // SDLOAD M "ZIP": the prompt
    g->f->m->bus.writeME0(kErlAbs, 0);
    g->tap(pc1500::Key::Cl);
    g->type("SDLOAD M \"ZIP\"");
    g->tap(pc1500::Key::Ent);
    CHECK(g->settle());
    g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
    if (lcd().rfind("RESUME?", 0) == 0) {  // the game BREAK left (testZipResume): not here
      g->tap(pc1500::Key::N);
      CHECK(g->settle());
      g->tap(pc1500::Key::Ent);
      CHECK(g->settle());
    }
  };
  auto key = [&](pc1500::Key k) {
    g->tap(k);
    CHECK(g->settle());
  };
  CHECK(has("West of House"));
  CHECK(g->command("OPEN MAILBOX"));
  toBasic();

  zip();
  CHECK(lcd() == "GAME FILE: /ZORK1.Z3_");
  key(pc1500::Key::Ent);  // the last game, from the start
  CHECK(has("West of House") && !has("OPEN MAILBOX"));
  toBasic();

  zip();  // F1: the directory; down to the story, ENTER
  key(pc1500::Key::F1);
  bool found = false;
  for (int i = 0; i < 8 && !found; i++) {
    if (lcd().rfind("ZORK1.Z3", 0) == 0) found = true;
    else key(pc1500::Key::Down);
  }
  CHECK(found);
  key(pc1500::Key::Ent);  // nothing, as in SDLOAD's browser
  CHECK(lcd().rfind("ZORK1.Z3", 0) == 0);
  key(pc1500::Key::L);  // L loads
  CHECK(has("West of House"));
  toBasic();

  zip();  // edited: CL, a name, the left arrow; not there
  key(pc1500::Key::Cl);
  CHECK(lcd() == "GAME FILE: _");
  g->type("NOSUCH.Z3X");
  CHECK(g->settle());
  key(pc1500::Key::Left);
  CHECK(lcd() == "GAME FILE: NOSUCH.Z3_");
  key(pc1500::Key::Ent);
  CHECK(has("Not found."));
  CHECK(lcd() == "GAME FILE: /ZORK1.Z3_");  // and again, the last game ready
  brk();  // BREAK at the prompt: BASIC
  CHECK(g->f->m->bus.readME0(kErlAbs) == 0);
  CHECK(g->f->run("A=5") == 0);
}

// ZIP's resume (2026-11-17, zmachine/DESIGN.md): BREAK at the input line
// leaves the game in RAM, sealed with a checksum; SDLOAD M "ZIP" again asks
// RESUME? -- ENTER takes the game up where it was, N starts a new one. A
// byte of the game changed since (BASIC's POKE): no question, GAME FILE.
void testZipResume() {
  auto g = zipStart("testZipResume", "zork1.z3");
  if (!g) return;
  auto has = [&](const std::string& text) { return g->transcript().find(text) != std::string::npos; };
  auto lcd = [&]() {
    std::string t;
    for (uint16_t a = 0x8001; a < 0x8001 + 26; a++) t += static_cast<char>(g->f->m->bus.readME0(a));
    return t.substr(0, t.find_last_not_of(' ') + 1);
  };
  auto toBasic = [&]() {  // BREAK (the ON key) at the input line
    g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
    g->f->m->cpu.pressOnKey();
    g->f->m->bus.ioPort().setOnKeyLine(true);
    g->f->m->cpu.requestMI();
    g->f->m->bus.ioPort().setOnKeyLine(false);
    CHECK(waitForIdle(*g->f->m, 20'000'000));
  };
  auto zip = [&]() {
    g->f->m->bus.writeME0(kErlAbs, 0);
    g->tap(pc1500::Key::Cl);
    g->type("SDLOAD M \"ZIP\"");
    g->tap(pc1500::Key::Ent);
    CHECK(g->settle());
    g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
  };
  auto key = [&](pc1500::Key k) {
    g->tap(k);
    CHECK(g->settle());
  };

  CHECK(g->command("OPEN MAILBOX"));
  toBasic();
  CHECK(g->f->run("A=5") == 0);  // BASIC meanwhile, its own variables only
  zip();
  CHECK(lcd() == "RESUME? (Y/N) _");
  key(pc1500::Key::Ent);
  CHECK(has("(Resumed)"));
  CHECK(g->command("TAKE LEAFLET"));  // the mailbox is still open
  CHECK(has("(Resumed)\nTAKE LEAFLET\nTaken."));  // a new console: the game's ">" was in the old one
  if (!has("(Resumed)\nTAKE LEAFLET\nTaken.")) {
    std::string t = g->transcript();
    std::printf("  resumed: ...%s\n", t.substr(t.size() > 300 ? t.size() - 300 : 0).c_str());
  }

  toBasic();  // a BREAK at the question keeps the game
  zip();
  CHECK(lcd() == "RESUME? (Y/N) _");
  g->f->m->cpu.pressOnKey();
  g->f->m->bus.ioPort().setOnKeyLine(true);
  g->f->m->cpu.requestMI();
  g->f->m->bus.ioPort().setOnKeyLine(false);
  CHECK(waitForIdle(*g->f->m, 20'000'000));
  zip();
  CHECK(lcd() == "RESUME? (Y/N) _");
  key(pc1500::Key::Y);
  key(pc1500::Key::Ent);
  CHECK(g->command("INVENTORY"));
  CHECK(has("A leaflet"));
  if (!has("A leaflet")) {
    std::string t = g->transcript();
    std::printf("  inventory: ...%s\n", t.substr(t.size() > 300 ? t.size() - 300 : 0).c_str());
  }

  toBasic();  // dynamic memory changed: no question
  {
    int e = g->f->run("A=PEEK &200");
    if (!e) e = g->f->run("POKE &200,255-A");
    CHECK(e == 0);
    if (e) std::printf("  POKE: error %d\n", e);
  }
  zip();
  CHECK(lcd() == "GAME FILE: /ZORK1.Z3_");

  key(pc1500::Key::Ent);  // N: a new game, and the old one's gone
  CHECK(g->command("OPEN MAILBOX"));
  toBasic();
  zip();
  CHECK(lcd() == "RESUME? (Y/N) _");
  key(pc1500::Key::N);
  key(pc1500::Key::Ent);
  CHECK(lcd() == "GAME FILE: /ZORK1.Z3_");
  toBasic();
  zip();
  CHECK(lcd() == "GAME FILE: /ZORK1.Z3_");

  key(pc1500::Key::Ent);  // QUIT: nothing to resume either
  CHECK(g->command("QUIT"));
  CHECK(g->command("Y"));
  g->tap(pc1500::Key::Ent);
  CHECK(g->settle());
  zip();
  CHECK(lcd() == "GAME FILE: /ZORK1.Z3_");
}

// The FL store (2026-11-02): FLSET/FLGET/FLRM/FLLS/FLDF, values that
// outlive the MCU's power.
void testFlStore() {
  auto f = bleFixture("testFlStore");
  if (!f) return;
  // C, at 7910H: a decimal (exponent, sign, digits) as exponent << 8 | the
  // first two digits; or, as LEN leaves it, a binary one (B2H at +4).
  auto c = [&]() { return (f->m->bus.readME0(0x7910) << 8) | f->m->bus.readME0(0x7912); };
  auto cInt = [&]() {
    if (f->m->bus.readME0(0x7914) == 0xB2) return (f->m->bus.readME0(0x7915) << 8) | f->m->bus.readME0(0x7916);
    return c() == 0 ? 0 : -1;
  };
  CHECK(f->run("FLDF") == 0);
  CHECK(f->shown() == "4080 OF 4080 BYTES FREE");
  CHECK(f->run("FLSET \"NAME\",\"HELLO\"") == 0);
  CHECK(f->run("A=123") == 0);
  CHECK(f->run("FLSET \"N\",A*2") == 0);
  CHECK(f->run("FLGET \"NAME\",B$") == 0);
  CHECK(f->run("C=LEN(B$)") == 0);
  CHECK(cInt() == 5);
  CHECK(f->run("FLGET \"N\",C") == 0);
  CHECK(c() == 0x0224);  // 246
  CHECK(f->run("FLGET \"NONE\",B$") == 0);  // no such key: blank
  CHECK(f->run("C=LEN(B$)") == 0);
  CHECK(cInt() == 0);
  CHECK(f->run("FLGET \"N\",B$") == 42);  // a number into a string
  CHECK(f->run("FLSET \"\",1") == 1);
  CHECK(f->run("FLSET \"A=B\",1") == 1);
  CHECK(f->run("FLSET \"ABCDEFGHIJKLMNOPQ\",1") == 1);  // 17 characters
  CHECK(f->run("FLLS") == 0);
  CHECK(f->shown(0x8002) == "NAME=\"HELLO\"");
  CHECK(f->run("FLDF") == 0);
  CHECK(f->shown() == "4057 OF 4080 BYTES FREE");  // 1+4+2+5, 1+1+9
  // The MCU starts afresh: still there, read from its flash again.
  f->mock->simulateColdBoot(true);
  for (int i = 0; i < 1'500'000; i++) stepOne(*f->m);  // its boot (~550 ms)
  CHECK(f->run("C=0") == 0);  // FLDF's result was up: its key ends it (testRestartInKeyWait)
  CHECK(f->run("FLGET \"N\",C") == 0);
  CHECK(c() == 0x0224);
  CHECK(f->run("FLRM \"N\"") == 0);
  CHECK(f->run("FLRM \"N\"") == 0);  // gone already: no error
  CHECK(f->run("FLGET \"N\",C") == 0);
  CHECK(c() == 0x0000);
}

// Milestone 4 (2026-11-02): with a link and MCONF BLDISP=1 the game goes to
// the app's Screen pane as DISPLAY records (zterm.c's mirror). Played here
// as the app plays them: the screen they make is the transcript, lines at
// most 80 wide, the prompt and what's typed as EDIT, the status lines as
// GAME; small frames make the same screen; a new link starts with the last
// 3K of the screen's records; BREAK closes the game and hides the status.
void testZipMirror() {
  auto g = zipStart("testZipMirror", "zork1.z3", -1, [](BleFixture& f) {
    CHECK(f.run("MCONF BLDISP=1") == 0);
    f.connect();
  });
  if (!g) return;
  auto* mock = g->f->mock;
  struct Screen {
    std::vector<std::string> lines;
    std::string edit;
    int cursor = -2;  // -2: no EDIT
    std::string location, score;
    bool game = false;
    int clears = 0, records = 0;
    bool longLine = false;
  };
  auto play = [](const std::vector<std::vector<uint8_t>>& payloads, Screen& s) {
    for (const auto& p : payloads)
      for (size_t at = 0; at + 2 <= p.size();) {
        uint8_t kind = p[at], len = p[at + 1];
        CHECK(at + 2 + len <= p.size());
        std::string text(p.begin() + static_cast<long>(at) + 2, p.begin() + static_cast<long>(at) + 2 + len);
        s.records++;
        if (kind == 4) {
          s.lines.clear();
          s.cursor = -2;
          s.clears++;
        } else if (kind == 2) {
          s.lines.push_back(text);
          s.longLine |= text.size() > 80;
          s.cursor = -2;
        } else if (kind == 3) {
          s.cursor = static_cast<int8_t>(text[0]);
          s.edit = text.substr(1);
        } else if (kind == 6) {
          s.game = len > 0;
          if (s.game) {
            uint8_t n = static_cast<uint8_t>(text[0]);
            s.location = text.substr(1, n);
            s.score = text.substr(1 + n);
          }
        }
        at += 2 + len;
      }
  };
  // The screen's text against the transcript, line breaks and wrapping's
  // spaces aside
  auto squash = [](std::string t) {
    t.erase(std::remove_if(t.begin(), t.end(), [](char c) { return c == ' ' || c == '\r' || c == '\n'; }), t.end());
    return t;
  };
  auto shown = [&](const Screen& s) {
    std::string t;
    for (const auto& l : s.lines) t += l;
    if (s.cursor != -2) t += s.edit;
    return squash(t);
  };

  Screen s;
  play(mock->bleDisplay(), s);
  CHECK(s.clears >= 1);  // GAME FILE's console, then the game's
  CHECK(shown(s) == squash(mock->ztermTranscript()));
  CHECK(s.cursor == static_cast<int>(s.edit.size()) && s.edit == ">");  // the prompt, nothing typed
  CHECK(s.game && s.location == "West of House" && s.score.rfind("Score: 0", 0) == 0);

  CHECK(g->command("OPEN MAILBOX"));
  g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);  // the turn's ENTER let go first
  g->type("REA");
  CHECK(g->settle());
  s = Screen{};
  play(mock->bleDisplay(), s);
  CHECK(s.edit == ">REA" && s.cursor == 4);
  CHECK(!s.longLine);
  CHECK(shown(s) == squash(mock->ztermTranscript() + "REA"));
  CHECK(g->command("D LEAFLET"));
  for (int i = 0; i < 60 && mock->ztermTranscript().size() < 3500; i++) CHECK(g->command("LOOK"));  // past 3K
  s = Screen{};
  play(mock->bleDisplay(), s);
  CHECK(shown(s) == squash(mock->ztermTranscript()));
  CHECK(s.score.find("Moves: ") != std::string::npos);

  // Small frames: the same screen, more of them
  size_t frames = mock->bleDisplay().size();
  mock->clearBleDisplay();
  mock->setBleDisplayMax(100);
  mock->simulateBleRelink();
  CHECK(g->command("LOOK"));
  for (const auto& p : mock->bleDisplay()) CHECK(p.size() <= 100);
  CHECK(mock->bleDisplay().size() > 3);
  (void)frames;

  // A new link: the last 3K, from a line's start
  Screen c;
  play(mock->bleDisplay(), c);
  CHECK(c.clears == 1);
  std::string t = mock->ztermTranscript();
  std::string caught;
  for (const auto& l : c.lines) caught += l;
  CHECK(squash(caught).size() <= 3072);
  CHECK(squash(t).size() > squash(caught).size());
  CHECK(squash(t).size() >= squash(caught + c.edit).size() &&
        squash(t).compare(squash(t).size() - squash(caught + c.edit).size(), std::string::npos,
                          squash(caught + c.edit)) == 0);
  CHECK(t.size() > 3072);
  // (2026-11-03: the catch-up is screen.c's, the last 3K of the records it
  // keeps -- whole lines as the mirror wrapped them, not the transcript's.)
  CHECK(!c.lines.empty() && t.find(c.lines[0]) != std::string::npos);

  // BLDISP=0: nothing more
  mock->clearBleDisplay();
  mock->setConfigValue(pc1500::ExpansionMock::kConfigBldisp, 0);
  CHECK(g->command("LOOK"));
  CHECK(mock->bleDisplay().empty());
  mock->setConfigValue(pc1500::ExpansionMock::kConfigBldisp, 1);

  // BREAK: the game closed -- its last text, and the status lines gone
  CHECK(g->command("LOOK"));
  mock->clearBleDisplay();
  g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
  g->f->m->cpu.pressOnKey();
  g->f->m->bus.ioPort().setOnKeyLine(true);
  g->f->m->cpu.requestMI();
  g->f->m->bus.ioPort().setOnKeyLine(false);
  g->keyAction(pc1500::Key::Ent, false, 60);  // (KEYSCAN_WAIT halts where BASIC idles: run on)
  Screen b;
  b.game = true;
  play(mock->bleDisplay(), b);
  CHECK(b.records > 0 && !b.game);
}

// The Screen pane (2026-11-03): BASIC's own screen, from its text buffers
// on the bus (screen.c, fed by Bus::writeME0 as GreenPAK2 IO12 feeds the
// MCU) -- a line as entered, PRINT's output, a listing the module ROM
// draws itself, CLS typed; nothing with BLDISP=0; a new link gets the
// history.
void testScreenBasic() {
  auto f = bleFixture("testScreenBasic");
  if (!f) return;
  CHECK(f->run("MCONF BLDISP=1") == 0);
  f->connect();
  auto settle = [&] {  // past the 20 ms a burst of writes takes to count as settled
    for (int i = 0; i < 40000; i++) stepOne(*f->m);
  };
  auto trim = [](std::string t) {
    t.erase(0, t.find_first_not_of(' '));
    return t;
  };
  auto records = [&] {
    std::vector<std::pair<int, std::string>> r;
    for (const auto& p : f->mock->bleDisplay())
      for (size_t at = 0; at + 2 <= p.size(); at += 2u + p[at + 1])
        r.push_back({p[at], trim(std::string(p.begin() + static_cast<long>(at) + 2,
                                             p.begin() + static_cast<long>(at) + 2 + p[at + 1]))});
    return r;
  };
  auto has = [&](int kind, const std::string& text) {
    for (const auto& [k, t] : records())
      if (k == kind && t == text) return true;
    for (const auto& [k, t] : records()) std::printf("    record %d \"%s\"\n", k, t.c_str());
    return false;
  };
  auto count = [&](int kind) {
    int n = 0;
    for (const auto& r : records()) n += r.first == kind;
    return n;
  };
  settle();
  f->mock->clearBleDisplay();
  CHECK(f->run("A=7*6") == 0);
  settle();
  CHECK(has(1, "A=7*6"));
  CHECK(f->run("PRINT A") == 0);
  settle();
  CHECK(has(2, "42"));

  f->mock->clearBleDisplay();
  CHECK(f->run("SDLS") == 0);
  settle();
  CHECK(count(2) >= 1);  // the listing, every row of it, and its summary
  CHECK(has(1, "SDLS"));  // the module keyword's own line, before its listing
  f->key(pc1500::Key::Cl);
  f->mock->clearBleDisplay();
  CHECK(f->run("SDDF") == 0);
  settle();
  CHECK(has(1, "SDDF"));
  CHECK(count(1) == 1);  // once: not again when the keyword's done

  f->mock->clearBleDisplay();
  CHECK(f->run("CLS") == 0);  // back at the prompt a few ms after ENTER: before it settles
  settle();
  CHECK(count(4) == 1);

  // BLDISP=0: nothing; on again: from nothing
  CHECK(f->run("MCONF BLDISP=0") == 0);
  settle();
  f->mock->clearBleDisplay();
  CHECK(f->run("PRINT 5") == 0);
  settle();
  CHECK(f->mock->bleDisplay().empty());
  CHECK(f->run("MCONF BLDISP=1") == 0);
  CHECK(f->run("PRINT 9") == 0);
  settle();
  CHECK(has(2, "9"));

  // A new link: CLEAR, then what's kept
  f->mock->clearBleDisplay();
  f->mock->simulateBleRelink();
  settle();
  auto r = records();
  CHECK(!r.empty() && r[0].first == 4);
  CHECK(has(2, "9"));
  bool five = false;  // PRINT 5 was with BLDISP=0
  for (const auto& x : r) five |= x.first == 2 && x.second == "5";
  CHECK(!five);
}

// The Screen pane through a SAVE and a RESTORE (2026-11-03: the user saw
// the mirror stop after a RESTORE on hardware): the pane still follows the
// transcript afterwards.
void testZipMirrorRestore() {
  auto g = zipStart("testZipMirrorRestore", "zork1.z3", -1, [](BleFixture& f) {
    CHECK(f.run("MCONF BLDISP=1") == 0);
    f.connect();
  });
  if (!g) return;
  auto* mock = g->f->mock;
  auto squash = [](std::string t) {
    t.erase(std::remove_if(t.begin(), t.end(), [](char c) { return c == ' ' || c == '\r' || c == '\n'; }), t.end());
    return t;
  };
  auto text = [&]() {  // the OUTPUT and EDIT records so far, as the pane shows them
    std::string lines, edit;
    for (const auto& p : mock->bleDisplay())
      for (size_t at = 0; at + 2 <= p.size(); at += 2u + p[at + 1]) {
        std::string t(p.begin() + static_cast<long>(at) + 2, p.begin() + static_cast<long>(at) + 2 + p[at + 1]);
        if (p[at] == 4) lines.clear(), edit.clear();
        if (p[at] == 2) lines += t, edit.clear();
        if (p[at] == 3) edit = t.substr(1);
      }
    return squash(lines + edit);
  };
  auto transcript = [&]() { return squash(mock->ztermTranscript()); };
  auto file = [&](const char* command) {
    CHECK(g->command(command));
    g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
    g->tap(pc1500::Key::Ent);
    CHECK(g->settle());
  };
  CHECK(g->command("OPEN MAILBOX"));
  file("SAVE");
  CHECK(text() == transcript());
  CHECK(g->command("TAKE LEAFLET"));
  file("RESTORE");
  CHECK(g->transcript().find("Restore from: ZORK1.SAV\nOk.\n") != std::string::npos);
  CHECK(text() == transcript());
  CHECK(g->command("INVENTORY"));
  CHECK(text() == transcript());
  if (text() != transcript()) std::printf("  pane:\n%s\n  transcript:\n%s\n", text().c_str(), transcript().c_str());
}

// The MCU starting afresh while a keyword waits for a key (2026-11-03: the
// user's ERROR 1 after switching the PC-1500 off and on at a result) -- the
// key wait resumes, the MCU's keyword and window are gone. The key ends the
// statement quietly (keywords.c: CONTINUE with none running is DONE), from
// the place rom.asm's KW_KEY kept on the stack.
void testRestartInKeyWait() {
  auto f = bleFixture("testRestartInKeyWait");
  if (!f) return;
  auto restart = [&] {
    f->mock->simulateColdBoot(true);
    for (int i = 0; i < 1'500'000; i++) stepOne(*f->m);  // its boot (~550 ms)
  };
  CHECK(f->run("FLDF") == 0);  // a SHOW, waiting
  restart();
  CHECK(f->run("A=1") == 0);   // its CL ends FLDF; then the statement
  CHECK(f->run("A=2") == 0);
  CHECK(f->run("SDLS") == 0);  // a listing, waiting
  restart();
  f->key(pc1500::Key::Cl);     // leaves it
  CHECK(f->run("A=4") == 0);
  CHECK(f->m->bus.readME0(kErlAbs) == 0);
}

// The same with the dongle's sleep (2026-11-03, on hardware: Enter was
// fine, Down drew garbage and then CL was ERROR 1). The MCU started afresh
// goes back to sleep 100 ms after the first key's wake, so the window
// floats; the first key in the restarted listing, whichever it is, ends it.
void testRestartInBrowseAsleep() {
  auto f = bleFixture("testRestartInBrowseAsleep", 0x4000, 0x2800, true);
  if (!f) return;
  sleepOn(*f, 0xFFFF);
  f->mock->setAsleepValue(0xFD);  // the second dongle's float
  CHECK(f->run("SDLS") == 0);     // a listing, waiting
  f->mock->simulateColdBoot(true);
  for (int i = 0; i < 1'500'000; i++) stepOne(*f->m);  // its boot (~550 ms)
  f->key(pc1500::Key::Down);  // ends it: not a step into a listing that's gone
  for (int i = 0; i < 400'000; i++) stepOne(*f->m);  // past the stray-wake sleep
  CHECK(f->mock->asleepNow());
  CHECK(f->run("A=4") == 0);
}

// A power cycle mid-game (2026-11-02): the PC-1500's RAM and the game
// survive, the MCU starts afresh -- no story channel, no console. ZIP
// reopens both from the path it kept, says so, and the key goes on.
void testZipPowerCycle() {
  auto g = zipStart("testZipPowerCycle", "zork1.z3");
  if (!g) return;
  auto has = [&](const std::string& text) { return g->transcript().find(text) != std::string::npos; };
  CHECK(g->command("OPEN MAILBOX"));
  CHECK(has("reveals a leaflet"));
  // The MCU alone: the next key finds no console.
  g->f->mock->simulateColdBoot(true);
  CHECK(g->command("TAKE LEAFLET"));  // the mailbox still open
  CHECK(has("(Resumed)"));
  CHECK(has("Taken."));
  if (!has("Taken.")) std::printf("  transcript:\n%s\n", g->transcript().c_str());
  // OFF and ON, the MCU's power going with the PC-1500's.
  g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
  g->tap(pc1500::Key::Off);  // ZIP's OFF: the ROM's power-off
  for (int i = 0; i < 2'000'000; i++) g->step();
  g->f->mock->simulateColdBoot(true);
  auto& m = *g->f->m;
  m.cpu.pressOnKey();
  m.bus.ioPort().setOnKeyLine(true);
  m.cpu.requestMI();
  for (int i = 0; i < 200'000; i++) g->step();
  m.bus.ioPort().setOnKeyLine(false);
  CHECK(g->settle());
  CHECK(g->command("INVENTORY"));
  CHECK(has("(Resumed)"));
  CHECK(has("A leaflet"));
  if (!has("A leaflet")) std::printf("  transcript:\n%s\n", g->transcript().c_str());
}

// ZWRAP, the console's word wrap from BASIC (2026-11-03): an FL store
// value, not an MCONF setting -- on with none, any number but 0 is on.
void testFlZwrap() {
  auto f = bleFixture("testFlZwrap");
  if (!f) return;
  CHECK(f->mock->flFlag("ZWRAP", true));  // none: the default
  CHECK(f->run("FLSET \"ZWRAP\",0") == 0);
  CHECK(!f->mock->flFlag("ZWRAP", true));
  CHECK(f->run("FLSET \"ZWRAP\",1") == 0);
  CHECK(f->mock->flFlag("ZWRAP", false));
  CHECK(f->run("FLSET \"ZWRAP\",LEN(\"AB\")") == 0);  // a binary number, as LEN leaves it
  CHECK(f->mock->flFlag("ZWRAP", false));
  CHECK(f->run("FLSET \"ZWRAP\",\"NO\"") == 0);  // a string: the default
  CHECK(f->mock->flFlag("ZWRAP", true) && !f->mock->flFlag("ZWRAP", false));
  CHECK(f->run("MCONF ZWRAP=0") != 0);  // not an MCONF setting
}

// The codes KEYSCAN_WAIT hands ZIP for the keys the console may use
// (KEYLOOP keeps the last in KEYC, V+96 = 6860H). Prints them.
void testZipKeyCodes() {
  auto g = zipStart("testZipKeyCodes", "zork1.z3");
  if (!g) return;
  g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
  struct { pc1500::Key k; const char* name; } keys[] = {
      {pc1500::Key::F1, "F1"},   {pc1500::Key::F2, "F2"},     {pc1500::Key::F3, "F3"},
      {pc1500::Key::F4, "F4"},   {pc1500::Key::F5, "F5"},     {pc1500::Key::F6, "F6"},
      {pc1500::Key::Left, "<"},  {pc1500::Key::Right, ">"},   {pc1500::Key::Up, "UP"},
      {pc1500::Key::Down, "DN"}, {pc1500::Key::Rcl, "RCL"},   {pc1500::Key::Sml, "SML"},
      {pc1500::Key::Cl, "CL"},   {pc1500::Key::Mode, "MODE"},
  };
  for (const auto& k : keys) {
    g->f->m->bus.writeME0(0x68E0, 0xEE);  // KEYC (zip.asm V+96)
    g->tap(k.k);
    CHECK(g->settle());
    std::printf("  %-4s -> %02X\n", k.name, g->f->m->bus.readME0(0x68E0));
  }
}

// ZIP's own ' [ ] (2026-12-02): SHOWLN draws the console's line through
// ROM1's user font with GLYPHS (codes 80H-82H at ZIPORG), ROM1's box for
// 27H no more; 785DH/785EH are put back at once, and the transcript keeps
// the plain apostrophe.
void testZipGlyphs() {
  auto g = zipStart("testZipGlyphs", "zork1.z3");
  if (!g) return;
  auto* m = g->f->m.get();
  const uint8_t font785D = m->bus.readME0(0x785D), font785E = m->bus.readME0(0x785E);
  CHECK(g->command("FOO"));
  std::string buf;  // LCDBUF (zip.asm 6DC0H): the line as drawn
  for (int i = 0; i < 26; i++) buf += static_cast<char>(m->bus.readME0(static_cast<uint16_t>(0x6DC0 + i)));
  std::printf("  LCD line: \"%s\"\n", buf.c_str());
  size_t at = buf.find('\x82');
  CHECK(at != std::string::npos && buf.find('\'') == std::string::npos);
  if (at == std::string::npos) return;
  pc1500::Lcd lcd;
  auto read = [&](uint16_t a) { return m->bus.readME0(a); };
  std::vector<uint8_t> cols;
  for (int c = 0; c < 5; c++) cols.push_back(lcd.columnBits(static_cast<int>(at) * 6 + c, true, read));
  CHECK(cols == std::vector<uint8_t>({0x00, 0x0B, 0x07, 0x00, 0x00}));
  CHECK(m->bus.readME0(0x785D) == font785D && m->bus.readME0(0x785E) == font785E);
  CHECK(g->transcript().find("I don't know the word") != std::string::npos);
}

void testZipTypingSpeed() {
  auto g = zipStart("testZipTypingSpeed", "zork1.z3", 10);
  if (!g) return;
  g->f->mock->setConfigValue(pc1500::ExpansionMock::kConfigSleepWait, 1000);
  // KEYLOOP's steps: the line after "sjp KEYWAIT" (3$), ZTSTART, ZTSEND,
  // DISP26 (the ROM's), SDONE.
  std::ifstream in(fs::path(kZipDir) / "zip.rst");
  std::string line;
  uint16_t keyBack = 0;
  bool inLoop = false, next = false;
  while (std::getline(in, line) && !keyBack) {
    if (line.find("KEYLOOP: sta") != std::string::npos) inLoop = true;
    if (!inLoop) continue;
    unsigned a = 0;
    if (next && std::sscanf(line.c_str(), " %4x", &a) == 1) keyBack = static_cast<uint16_t>(a);
    if (line.find("sjp KEYWAIT") != std::string::npos) next = true;
  }
  const uint16_t zstart = zipLabel("ZTSTART: psh"), zsend = zipLabel("ZTSEND: ldi");
  const uint16_t sdone = zipLabel("SDONE:  ldi"), disp = 0xED3B;
  CHECK(keyBack && zstart && zsend && sdone);
  std::printf("  KEYLOOP's key %04X, ZTSTART %04X, ZTSEND %04X, SDONE %04X\n", keyBack, zstart, zsend, sdone);
  const double ms = 1300.0;  // cycles per ms
  // KEYSCAN_WAIT holds the last key (the ENTER that started the game) until
  // it has scanned no key a few times (ZipGame::command()).
  g->keyAction(pc1500::Key::Ent, false, pc1500::basic::kIdleFrames);
  // Typing, then a pause before the last few keys: 1.5 s (past SLEEPWAIT
  // 1000: DORMANT), then 12 s (past POWMANDELAY 10: POWMAN).
  const std::string text = "OPEN MAILBOX";
  for (size_t i = 0; i < text.size(); i++) {
    char c = text[i];
    long pauseMs = i == 5 ? 1500 : i == 8 ? 12000 : 0;
    for (long k = 0; k < pauseMs * 1300; k++) g->step();
    if (pauseMs) std::printf("  (%ld ms without a key)\n", pauseMs);
    std::deque<pc1500::basic::QueuedKeyAction> actions;
    if (!pc1500::basic::charToTapActions(c, &actions)) continue;
    long long t0 = g->cycles, tKey = -1, tWake = -1, tSend = -1, tDisp = -1, tDone = -1;
    bool sawDisp = false;
    for (const auto& a : actions) {
      g->f->m->bus.setKeyState(a.key, a.pressed);
      for (long i = 0; i < static_cast<long>(a.framesToWait) * kCyclesPerFrame; i++) {
        uint16_t pc = g->f->m->cpu.p();
        if (tKey < 0 && pc == keyBack) tKey = g->cycles;
        if (tKey >= 0 && tWake < 0 && pc == zstart) tWake = g->cycles;
        if (tWake >= 0 && tSend < 0 && pc == zsend) tSend = g->cycles;
        if (tSend >= 0 && !sawDisp && pc == disp) { tDisp = g->cycles; sawDisp = true; }
        if (sawDisp && tDone < 0 && pc == sdone) tDone = g->cycles;
        g->step();
      }
    }
    CHECK(g->settle());
    auto at = [&](long long t) { return t < 0 ? -1.0 : (t - t0) / ms; };
    std::printf("  '%c': key read %6.1f, wake %6.1f, KEY sent %6.1f, LCD %6.1f, DONE %6.1f ms; asleep %d\n", c,
                at(tKey), at(tWake), at(tSend), at(tDisp), at(tDone), g->f->mock->asleepNow());
  }
  CHECK(g->f->mock->sleepCount() > 0 && g->f->mock->powmanCount() > 0);  // both pauses slept

  // SLEEPWAIT 0 with POWMANDELAY 10 (the dongle, 2026-11-01): a DORMANT
  // sleep after every key, which the next key's write ends at once. With the
  // old bug -- that write taken for the 10 s alarm -- every key was a POWMAN
  // sleep and wake instead, the story reopened over the SD bridge: ~0.3 s.
  g->f->mock->setConfigValue(pc1500::ExpansionMock::kConfigSleepWait, 0);
  auto doneMs = [&](char c) {  // the key down to KEYLOOP's DONE
    std::deque<pc1500::basic::QueuedKeyAction> actions;
    if (!pc1500::basic::charToTapActions(c, &actions)) return -1.0;
    long long t0 = g->cycles, tDone = -1;
    bool sawDisp = false;
    for (const auto& a : actions) {
      g->f->m->bus.setKeyState(a.key, a.pressed);
      for (long i = 0; i < static_cast<long>(a.framesToWait) * kCyclesPerFrame; i++) {
        uint16_t pc = g->f->m->cpu.p();
        if (pc == disp) sawDisp = true;
        if (sawDisp && tDone < 0 && pc == sdone) tDone = g->cycles;
        g->step();
      }
    }
    for (long i = 0; i < 2'000'000 && tDone < 0; i++) {  // a slow key: on until its DONE
      uint16_t pc = g->f->m->cpu.p();
      if (pc == disp) sawDisp = true;
      if (sawDisp && pc == sdone) tDone = g->cycles;
      g->step();
    }
    CHECK(g->settle());
    return tDone < 0 ? -1.0 : (tDone - t0) / ms;
  };
  for (int bug = 0; bug < 2; bug++) {
    g->f->mock->setDormantWakeAsAlarm(bug != 0);
    int powman0 = g->f->mock->powmanCount();
    double worst = 0;
    for (char c : std::string("NORTH")) {
      int deaf0 = g->f->mock->deafWrites();
      double t = doneMs(c);
      std::printf("    '%c' %.1f ms, %d writes lost going to sleep\n", c, t, g->f->mock->deafWrites() - deaf0);
      CHECK(t > 0);
      if (t > worst) worst = t;
    }
    int powmans = g->f->mock->powmanCount() - powman0;
    std::printf("  SLEEPWAIT 0, POWMANDELAY 10%s: slowest key %.1f ms, %d POWMAN sleeps\n",
                bug ? ", the old alarm bug" : "", worst, powmans);
    if (bug) {
      CHECK(powmans >= 4);
      CHECK(worst > 250);
    } else {
      CHECK(powmans == 0);
      CHECK(worst < 150);  // a key may lose a write or two in DORMANT's deaf entry: ~41 ms each
    }
  }
  g->f->mock->setDormantWakeAsAlarm(false);
}

// BREAK at a key wait leaves the game at once, as QUIT does.
void testZipBreak() {
  auto g = zipStart("testZipBreak", "zork1.z3");
  if (!g) return;
  g->f->m->cpu.pressOnKey();
  g->f->m->bus.ioPort().setOnKeyLine(true);
  g->f->m->cpu.requestMI();
  g->f->m->bus.ioPort().setOnKeyLine(false);
  CHECK(waitForIdle(*g->f->m, 20'000'000));
  CHECK(g->f->run("A=5") == 0);
  CHECK(g->f->m->bus.readME0(0x7900) == 0x00 && g->f->m->bus.readME0(0x7902) == 0x50);  // A = 5
}

// Peer-to-peer (2026-09-28, BLE_PROTOCOL.md "Peer-to-peer files"): the fake
// peer plays the other PC-1500. Its waits count STATUS checks, one per POLL.

static std::vector<uint8_t> testBytes(size_t n) {
  std::vector<uint8_t> v(n);
  for (size_t i = 0; i < n; i++) v[i] = static_cast<uint8_t>(i * 7 + 3);
  return v;
}

// BLADV waits (POLLing) until a peer connects, then says who; BREAK stops
// the wait and the advertising.
void testBleAdvertiseWaitsForPeer() {
  auto f = bleFixture("testBleAdvertiseWaitsForPeer");
  if (!f) return;
  f->mock->setBlePeerConnectsAfter(3, "ZAPHOD");
  CHECK(f->run("BLADV") == 0);
  CHECK(f->shown() == "CONNECTED: ZAPHOD");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->bleConnected());
  CHECK(f->run("BLDISC") == 0);

  f->mock->setBlePeerConnectsAfter(-1, "");
  CHECK(f->runThenBreak("BLADV") == 0);
  CHECK(!f->mock->bleAdvertising());
  CHECK(!f->mock->bleConnected());
  CHECK(f->run("BLADV 1") == 1);  // no arguments
}

// Pairing (2026-10-03, BLE_PROTOCOL.md sec.7). An unpaired peer refuses
// BLCON: the reason, then ERROR 40. BLPAIR shows the code for Y/N and waits
// for the peer's user; a pairing leaves the link up, as BLCON's. BLUNPAIR
// forgets one by name, or all after a Y. BLADV answers a connector's
// pairing with the code's Y/N.
void testBlePairing() {
  auto f = bleFixture("testBlePairing");
  if (!f) return;
  f->mock->setBlePeerPaired("MARVIN", false);
  CHECK(f->run("BLCON \"MARVIN\"") == 0);
  CHECK(f->shown() == "BLE: NOT PAIRED - BLPAIR");
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 40);
  CHECK(!f->mock->bleConnected());

  // Refused here: nothing changes.
  CHECK(f->run("BLPAIR \"marvin\"") == 0);
  CHECK(f->shown() == "PAIR CODE 123456 Y/N");
  f->key(pc1500::Key::N);
  CHECK(f->m->bus.readME0(kErlAbs) == 0);
  CHECK(!f->mock->blePeerPaired("MARVIN"));

  // Refused there.
  f->mock->setBlePeerPairAnswer(false, 2);
  CHECK(f->run("BLPAIR \"MARVIN\"") == 0);
  f->key(pc1500::Key::Y);
  CHECK(f->shown() == "BLPAIR: REFUSED");
  f->key(pc1500::Key::Ent);
  CHECK(!f->mock->blePeerPaired("MARVIN"));

  // Accepted on both sides, picked from the listing with P.
  f->mock->setBlePeerPairAnswer(true, 3);
  CHECK(f->run("BLPAIR") == 0);
  CHECK(f->shown(0x8002) == "MARVIN");
  f->key(pc1500::Key::P);
  CHECK(f->shown() == "PAIR CODE 123456 Y/N");
  f->key(pc1500::Key::Y);
  CHECK(f->shown() == "CONNECTED: MARVIN");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->blePeerPaired("MARVIN"));
  CHECK(f->mock->bleConnected());
  CHECK(f->run("BLDISC") == 0);
  f->connect();  // BLCON just works now

  CHECK(f->run("BLUNPAIR \"NOBODY\"") == 40);
  CHECK(f->run("BLUNPAIR \"MARVIN\"") == 0);
  CHECK(!f->mock->blePeerPaired("MARVIN"));
  f->mock->setBlePeerPaired("MARVIN", true);
  CHECK(f->run("BLUNPAIR") == 0);
  CHECK(f->shown() == "FORGET ALL PAIRINGS Y/N");
  f->key(pc1500::Key::N);
  CHECK(f->mock->blePeerPaired("MARVIN"));
  CHECK(f->run("BLUNPAIR") == 0);
  f->key(pc1500::Key::Y);
  CHECK(!f->mock->blePeerPaired("MARVIN"));

  // ECINIT (2026-10-18): asks first; anything but Y leaves everything be.
  // (Y erases and restarts both machines -- REBOOT -- not run here.)
  CHECK(f->run("ECINIT 1") == 1);
  CHECK(f->run("ECINIT") == 0);
  CHECK(f->shown() == "ERASE ALL SETTINGS? Y/N");
  f->key(pc1500::Key::N);
  CHECK(f->mock->factoryResets() == 0);

  // BLADV: a connector asks to pair; Y pairs and links it.
  CHECK(f->run("BLDISC") == 0);
  f->mock->bleRequestPairing("ZAPHOD");
  CHECK(f->run("BLADV") == 0);
  CHECK(f->shown() == "PAIR CODE 123456 Y/N");
  f->key(pc1500::Key::Y);
  CHECK(f->mock->blePairAnswered() == 1);
  CHECK(f->shown() == "CONNECTED: ZAPHOD");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->bleConnected());
}

// BLPUT offers the program, memory, or a card file; the peer's answer
// decides. Each form's bytes are what the matching SDSAVE would write.
void testBlePutToPeer() {
  auto f = bleFixture("testBlePutToPeer");
  if (!f) return;
  CHECK(f->run("BLPUT") == 40);  // no link
  f->connect();
  CHECK(f->typeProgram("10 PRINT 1\n20 END\n"));
  std::vector<uint8_t> program = f->program();

  f->mock->setBlePeerAnswer(true, 2);
  CHECK(f->run("BLPUT") == 0);
  CHECK(f->mock->bleReceived().kind == 0);
  CHECK(f->mock->bleReceived().name.empty());
  CHECK(ce158Program(f->mock->bleReceived().data) == program);

  CHECK(f->run("POKE &4400,1,2,3,4") == 0);
  f->mock->setBlePeerAnswer(true, 1);
  CHECK(f->run("BLPUT M &4400,&4403,&4401") == 0);
  const std::vector<uint8_t> mExpected = ce158File(0x42, "", 0x4400, 0x4401, {1, 2, 3, 4});
  CHECK(f->mock->bleReceived().kind == 1);
  CHECK(f->mock->bleReceived().size == mExpected.size());
  CHECK(f->mock->bleReceived().data == mExpected);

  std::vector<uint8_t> file = testBytes(13000);  // several 1K pieces, and 4K steps (2026-11-18)
  {
    std::ofstream out(f->sdDir / "F.BIN", std::ios::binary);
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
  }
  f->mock->setBlePeerAnswer(true, 1);
  CHECK(f->run("BLPUT SD M \"F.BIN\"") == 0);
  CHECK(f->mock->bleReceived().kind == 1);
  CHECK(f->mock->bleReceived().name == "F.BIN");
  CHECK(f->mock->bleReceived().data == file);
  f->mock->setBlePeerAnswer(true, 1);
  CHECK(f->run("BLPUT SD \"F.BIN\"") == 0);
  CHECK(f->mock->bleReceived().kind == 0);
  CHECK(f->run("BLPUT SD \"NOPE.BIN\"") == 40);

  f->mock->setBlePeerAnswer(false, 1);
  CHECK(f->run("BLPUT") == 0);
  CHECK(f->shown() == "BLPUT: REFUSED");
  f->key(pc1500::Key::Ent);

  f->mock->setBlePeerAnswer(true, -1);  // never answers
  CHECK(f->runThenBreak("BLPUT") == 0);
  CHECK(f->mock->bleWithdrawn());
}

// BLGET takes the peer's offer: into memory (a BASIC file as the program,
// an M file at its header's address), or onto the card under its own name.
void testBleGetFromPeer() {
  auto f = bleFixture("testBleGetFromPeer");
  if (!f) return;
  CHECK(f->run("BLGET") == 40);  // no link
  f->connect();
  CHECK(f->typeProgram("10 PRINT 2\n20 END\n"));
  std::vector<uint8_t> program = f->program();
  CHECK(f->run("NEW") == 0);
  f->mock->bleOfferToUs(0, "", program);
  CHECK(f->run("BLGET") == 0);
  CHECK(f->program() == program);

  f->mock->bleOfferToUs(1, "", {0x44, 0x00, 0x00, 0x00, 5, 6, 7, 8});
  CHECK(f->run("BLGET") == 0);
  CHECK(f->m->bus.readME0(0x4400) == 5 && f->m->bus.readME0(0x4403) == 8);

  std::vector<uint8_t> file = testBytes(3000);
  auto onCard = [&](const char* name) {
    std::ifstream in(f->sdDir / name, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  f->mock->bleOfferToUs(1, "THEIRS.BIN", file);
  CHECK(f->run("BLGET \"G.BIN\"") == 0);
  CHECK(onCard("G.BIN") == file);

  std::vector<uint8_t> other = testBytes(10);
  f->mock->bleOfferToUs(0, "", other);
  CHECK(f->run("BLGET \"G.BIN\"") == 0);
  CHECK(f->shown() == "FILE EXISTS. OVERWRITE Y/N");
  f->key(pc1500::Key::N);
  CHECK(f->mock->bleOfferPending());  // still the peer's to withdraw or resend
  CHECK(onCard("G.BIN") == file);
  CHECK(f->run("BLGET \"G.BIN\",-Y") == 0);
  CHECK(onCard("G.BIN") == other);

  CHECK(f->runThenBreak("BLGET") == 0);  // nothing offered: waits until BREAK
}

// BLGET from the app (2026-11-17): no BLPUT there. BLGET "name" fetches the
// app's file onto the card at once; a bare BLGET is BLLOAD's browse.
void testBleGetFromHost() {
  auto f = bleFixture("testBleGetFromHost");
  if (!f) return;
  f->mock->setBlePeerIsServer(true);
  f->connect();
  auto onCard = [&](const char* name) {
    std::ifstream in(f->sdDir / name, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  std::vector<uint8_t> file = testBytes(3000);
  f->mock->bleFiles()["ZIP"] = file;
  CHECK(f->run("BLGET \"ZIP\"") == 0);
  CHECK(onCard("ZIP") == file);

  // a big one: 4 KB a step, with "BLGET: n/size" between (2026-11-18: all in
  // one step, 85 KB outran the MCU's 30 s command watchdog -- ERROR 1)
  std::vector<uint8_t> big = testBytes(20000);
  f->mock->bleFiles()["BIG"] = big;
  CHECK(f->run("BLGET \"BIG\"") == 0);
  CHECK(onCard("BIG") == big);
  f->mock->bleFiles().erase("BIG");  // the bare BLGET below picks the first file

  std::vector<uint8_t> other = testBytes(10);
  f->mock->bleFiles()["ZIP"] = other;
  CHECK(f->run("BLGET \"ZIP\"") == 0);
  CHECK(f->shown() == "FILE EXISTS. OVERWRITE Y/N");
  f->key(pc1500::Key::N);
  CHECK(onCard("ZIP") == file);
  CHECK(f->run("BLGET \"ZIP\",-Y") == 0);
  CHECK(onCard("ZIP") == other);

  CHECK(f->run("BLGET \"NONE.BIN\"") == 40);  // not on the app: the card is left alone
  CHECK(!std::filesystem::exists(f->sdDir / "NONE.BIN"));

  // a bare BLGET browses the app's folder, and G gets the pick onto the card
  // (2026-11-18: it was BLLOAD's browse, and L loaded it into memory)
  CHECK(f->typeProgram("10 PRINT 3\n20 END\n"));
  std::vector<uint8_t> program = f->program();
  CHECK(f->run("BLSAVE \"P\"") == 0);
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("BLGET") == 0);
  f->key(pc1500::Key::L);  // not BLGET's key: nothing happens
  CHECK(!std::filesystem::exists(f->sdDir / "P"));
  f->key(pc1500::Key::G);
  CHECK(onCard("P") == f->mock->bleFiles()["P"]);
  CHECK(f->program().empty() || f->program() != program);  // not loaded
}

// The CE-150 printer/plotter's keywords (2026-09-30), drawn on the fake
// peer as PLOT lines -- in quarter steps (RP2350/plotter.h: 4 per CE-150
// step), y up the paper. No link is ERROR 27; out-of-range values ERROR 19,
// the wrong mode ERROR 73, as the CE-150's own ROM.
void testCe150Plotter() {
  auto f = bleFixture("testCe150Plotter");
  if (!f) return;
  using Line = pc1500::ExpansionMock::BlePlotLine;
  auto lines = [&]() { return f->mock->blePlotLines(); };
  auto same = [](const Line& l, int pen, int x0, int y0, int x1, int y1) {
    bool ok = l.pen == pen && l.x0 == x0 && l.y0 == y0 && l.x1 == x1 && l.y1 == y1;
    if (!ok)
      std::printf("  line pen %d (%d,%d)-(%d,%d), expected pen %d (%d,%d)-(%d,%d)\n", l.pen, l.x0, l.y0, l.x1, l.y1,
                  pen, x0, y0, x1, y1);
    return ok;
  };

  CHECK(f->run("GRAPH") == 27);  // no printer
  CHECK(f->run("LPRINT 1") == 27);
  f->connect();

  // The E6 group has this module's own codes, the F0 group the CE-150's.
  CHECK(f->typeProgram("10 CSIZE 1:COLOR 0:TEXT\n"));
  std::vector<uint8_t> program = f->program();
  auto has = [&](uint8_t hi, uint8_t lo) {
    for (size_t i = 0; i + 1 < program.size(); i++)
      if (program[i] == hi && program[i + 1] == lo) return true;
    return false;
  };
  CHECK(has(0xE1, 0xC0));  // CSIZE
  CHECK(has(0xF0, 0xB5));  // COLOR
  CHECK(has(0xE1, 0xC6));  // TEXT
  f->key(pc1500::Key::Cl);
  f->key(pc1500::Key::Mode);  // PRO -> RUN mode
  CHECK(f->run("RUN") == 0);

  // TEXT mode: a string from the left, then the next line (12 steps at CSIZE 1).
  CHECK(f->run("TEXT") == 0);
  CHECK(f->run("CSIZE 1") == 0);
  f->mock->clearBlePlot();
  CHECK(f->run("LPRINT \"AB\"") == 0);
  CHECK(!lines().empty());
  int32_t minX = 9999, maxX = -9999;
  for (const Line& l : lines()) {
    minX = std::min({minX, l.x0, l.x1});
    maxX = std::max({maxX, l.x0, l.x1});
  }
  CHECK(minX >= 0 && maxX < 48);  // two 24-quarter-step cells
  CHECK(f->mock->blePlotX() == 0);
  int32_t y = f->mock->blePlotY();
  CHECK(y == -48);
  // A number alone is right-justified: "12" in columns 34-35 of 36.
  f->mock->clearBlePlot();
  CHECK(f->run("LPRINT 12") == 0);
  minX = 9999;
  for (const Line& l : lines()) minX = std::min({minX, l.x0, l.x1});
  CHECK(minX >= 34 * 24 && minX < 35 * 24);
  CHECK(f->mock->blePlotY() == y - 48);
  CHECK(f->run("CSIZE 9") == 0);
  CHECK(f->run("LPRINT 12345") == 76);  // wider than CSIZE 9's 4 columns
  CHECK(f->run("CSIZE 0") == 19);
  CHECK(f->run("LCURSOR 4") == 19);
  CHECK(f->run("LCURSOR 3") == 0);
  CHECK(f->run("ROTATE 1") == 73);  // GRAPH only
  CHECK(f->run("SORGN") == 73);

  // GRAPH mode: the pen goes to the left edge, which is the origin.
  CHECK(f->run("GRAPH") == 0);
  CHECK(f->run("LF 1") == 73);  // TEXT only
  CHECK(f->mock->blePlotX() == 0);
  int32_t oy = f->mock->blePlotY();
  f->mock->clearBlePlot();
  CHECK(f->run("LINE (0,0)-(100,0)") == 0);
  CHECK(lines().size() == 1 && same(lines()[0], 0, 0, oy, 400, oy));
  CHECK(f->run("LINE -(100,100),0,2") == 0);  // from the pen, in pen 2
  CHECK(lines().size() == 2 && same(lines()[1], 2, 400, oy, 400, oy + 400));
  CHECK(f->run("RLINE -(-50,0)") == 0);  // relative; pen 2 still
  CHECK(lines().size() == 3 && same(lines()[2], 2, 400, oy + 400, 200, oy + 400));
  f->mock->clearBlePlot();
  CHECK(f->run("LINE (10,10)-(20,20),0,1,B") == 0);  // a box: across, up, back, down
  CHECK(lines().size() == 4);
  if (lines().size() == 4) {
    CHECK(same(lines()[0], 1, 40, oy + 40, 80, oy + 40));
    CHECK(same(lines()[1], 1, 80, oy + 40, 80, oy + 80));
    CHECK(same(lines()[2], 1, 80, oy + 80, 40, oy + 80));
    CHECK(same(lines()[3], 1, 40, oy + 80, 40, oy + 40));
  }
  f->mock->clearBlePlot();
  CHECK(f->run("LINE (0,0)-(100,0),1") == 0);  // 2-step dashes: 25 in 100 steps
  CHECK(lines().size() == 25);
  f->mock->clearBlePlot();
  CHECK(f->run("LINE (0,0)-(50,50),9") == 0);  // pen up
  CHECK(lines().empty());
  CHECK(f->mock->blePlotX() == 200 && f->mock->blePlotY() == oy + 200);
  CHECK(f->run("LINE (0,0)-(300,0),0") == 0);  // off the paper: stops at its side
  CHECK(!lines().empty() && same(lines().back(), 1, 0, oy, 860, oy));
  CHECK(f->mock->blePlotX() == 860);
  // SORGN makes the pen's position the origin.
  CHECK(f->run("GLCURSOR (100,100)") == 0);
  CHECK(f->run("SORGN") == 0);
  f->mock->clearBlePlot();
  CHECK(f->run("LINE (0,0)-(10,0)") == 0);
  CHECK(lines().size() == 1 && same(lines()[0], 1, 400, oy + 400, 440, oy + 400));
  CHECK(f->run("COLOR 4") == 19);
  CHECK(f->run("ROTATE 4") == 19);
  CHECK(f->run("LINE (3000,0)") == 19);
  CHECK(f->run("LINE (0,0)-(1,1),,,B,1") == 1);

  // In a program, with expressions, as GLOBE.BAS draws (its lines replace
  // the program above).
  f->key(pc1500::Key::Cl);
  f->key(pc1500::Key::Mode);  // RUN -> PRO, to type it
  CHECK(f->typeProgram("10 GRAPH:X=50:Y=-20:T=0\n20 LINE -(X,Y),T\n"));
  f->key(pc1500::Key::Cl);
  f->key(pc1500::Key::Mode);
  f->mock->clearBlePlot();
  CHECK(f->run("RUN") == 0);
  CHECK(lines().size() == 1 && same(lines()[0], 1, 0, oy + 400, 200, oy + 320));  // GRAPH keeps the pen

  // TEST: a box in each pen.
  f->mock->clearBlePlot();
  CHECK(f->run("TEST") == 0);
  CHECK(lines().size() == 16);
  if (lines().size() == 16)
    for (int i = 0; i < 16; i++) CHECK(lines()[i].pen == i / 4);

  // LLIST: two lines at CSIZE 2, 24 steps apart.
  f->key(pc1500::Key::Cl);
  f->key(pc1500::Key::Mode);  // RUN -> PRO
  CHECK(f->typeProgram("10 REM HI\n20 END\n"));
  y = f->mock->blePlotY();
  f->mock->clearBlePlot();
  CHECK(f->run("LLIST") == 0);
  CHECK(!lines().empty());
  CHECK(f->mock->blePlotY() == y - 2 * 96);

  // LLIST "label" (2026-10-01): the line that starts with it, or from it on.
  CHECK(f->typeProgram("10 \"A\" REM 1\n20 \"B\" REM 2\n30 REM 3\n"));
  y = f->mock->blePlotY();
  CHECK(f->run("LLIST \"B\"") == 0);
  CHECK(f->mock->blePlotY() == y - 96);
  CHECK(f->run("LLIST \"B\",") == 0);
  CHECK(f->mock->blePlotY() == y - 3 * 96);
  CHECK(f->run("LLIST \"Z\"") == 11);

  // LPRINT USING (GRAPH mode only): each drawn exactly as LPRINT draws the
  // text the manual's rules give (pp.80-83).
  CHECK(f->run("LPRINT USING \"##\";1") == 73);  // TEXT mode
  CHECK(f->run("GRAPH") == 0);
  auto drawn = [&](const std::string& statement, int* erl) {
    CHECK(f->run("GLCURSOR (0,-300)") == 0);
    f->mock->clearBlePlot();
    *erl = f->run(statement);
    return f->mock->blePlotLines();
  };
  auto sameAs = [&](const std::string& statement, const std::string& text) {
    int e1, e2;
    auto got = drawn(statement, &e1);
    auto want = drawn("LPRINT USING;\"" + text + "\"", &e2);  // with no format (formats last)
    bool same = e1 == 0 && e2 == 0 && got.size() == want.size() && !got.empty();
    for (size_t i = 0; same && i < got.size(); i++)
      same = got[i].x0 == want[i].x0 && got[i].y0 == want[i].y0 && got[i].x1 == want[i].x1 && got[i].y1 == want[i].y1;
    if (!same) {
      std::printf("  %s: not drawn as \"%s\" (ERL %d, %zu lines, %zu expected)\n", statement.c_str(), text.c_str(), e1,
                  got.size(), want.size());
      for (size_t i = 0; i < got.size() && i < want.size(); i++)
        if (got[i].x0 != want[i].x0 || got[i].y0 != want[i].y0) {
          std::printf("  first difference, line %zu: (%d,%d) vs (%d,%d)\n", i, got[i].x0, got[i].y0, want[i].x0,
                      want[i].y0);
          break;
        }
    }
    return same;
  };
  CHECK(sameAs("LPRINT USING \"####.##\";3.14159", "   3.14"));  // decimals cut, not rounded
  CHECK(sameAs("LPRINT USING \"###.###\";-3.14159", " -3.141"));
  CHECK(sameAs("LPRINT USING \"*######\";1234", " **1234"));
  CHECK(sameAs("LPRINT USING \"+###.##^\";3.14159", "+3.14E 00"));
  CHECK(sameAs("LPRINT USING \"###,###,###\";246813", "  246,813"));
  CHECK(sameAs("LPRINT USING \"&&&\";\"ABCDEF\"", "ABC"));
  CHECK(sameAs("LPRINT USING \"&&&&###\";\"AB\";12", "AB   12"));  // 4 + 3 wide
  CHECK(sameAs("LPRINT USING \"##.#\";1.25", " 1.2"));
  CHECK(f->run("LPRINT USING \"##.#\"") == 0);
  CHECK(sameAs("LPRINT 1.25", " 1.2"));  // the format lasts...
  CHECK(f->run("LPRINT USING \"##.#\"") == 0);
  CHECK(sameAs("LPRINT USING;1.25", "1.25"));  // ...until USING alone
  int erl;
  drawn("LPRINT USING \"##\";1234", &erl);
  CHECK(erl == 36);  // too wide for the field
  CHECK(f->run("LPRINT USING") == 0);

  // GRAPH mode's bare LPRINT (p.123): the pen returns and the paper feeds,
  // but the counters don't change -- the next LINE is that much over.
  CHECK(f->run("SORGN") == 0);
  CHECK(f->run("GLCURSOR (150,30)") == 0);
  int32_t ly = f->mock->blePlotY();
  CHECK(f->run("LPRINT") == 0);
  CHECK(f->mock->blePlotX() == 0 && f->mock->blePlotY() == ly - 96);
  f->mock->clearBlePlot();
  CHECK(f->run("LINE -(160,30),0") == 0);  // believed 10 steps right of the pen
  CHECK(lines().size() == 1 && same(lines()[0], lines()[0].pen, 0, ly - 96, 40, ly - 96));
  CHECK(f->run("TEXT") == 0);

  // A peer that doesn't take PLOT is no printer either.
  f->mock->setBlePeerPlots(false);
  CHECK(f->run("LPRINT \"X\"") == 27);
  f->mock->setBlePeerPlots(true);
}

#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
// The firmware's basic_xlate (2026-10-01) on its own: a program's E1C0-E1C6
// become E680-E686 as it's saved and back as it's loaded, only in real
// tokens -- not a line number, not quoted text, not the module's other E1
// keywords -- however the transfer is cut into chunks.
// The external keyboard's layouts (2026-10-07, MCONF KBDLAYOUT): a key
// reports its US position, and the layout -- French AZERTY, German,
// Spanish, Belgian AZERTY -- says what's printed on it: the keys the
// sequencer then taps on the PC-1500.
void testKbdLayouts() {
  // The keys one report taps, in order (Shift included).
  auto taps = [](uint8_t layout, uint8_t mods, uint8_t usage) {
    kbd_seq_t s;
    kbd_seq_init(&s);
    s.layout = layout;
    uint8_t report[8] = {mods, 0, usage, 0, 0, 0, 0, 0};
    kbd_seq_report(&s, report, 0);
    std::vector<uint8_t> keys;
    for (uint16_t i = s.head; i != s.tail; i = static_cast<uint16_t>((i + 1) % KBD_QUEUE_LEN))
      if (s.queue[i].pressed) keys.push_back(s.queue[i].key);
    return keys;
  };
  using K = std::vector<uint8_t>;
  const uint8_t US = KBD_LAYOUT_US, FR = KBD_LAYOUT_FR, SHIFT = 0x02, ALTGR = 0x40;
  CHECK(taps(US, 0, 0x14) == K{KBD_K_Q});                // US: the Q key is Q
  CHECK(taps(FR, 0, 0x14) == K{KBD_K_A});                // AZERTY: it's A
  CHECK(taps(FR, 0, 0x04) == K{KBD_K_Q});
  CHECK(taps(FR, 0, 0x1A) == K{KBD_K_Z});
  CHECK(taps(FR, 0, 0x1D) == K{KBD_K_W});
  CHECK(taps(FR, 0, 0x33) == K{KBD_K_M});                // M is right of L
  CHECK(taps(FR, 0, 0x10) == (K{KBD_K_SHIFT, KBD_K_MINUS}));  // , where US M is
  CHECK(taps(FR, SHIFT, 0x1F) == K{KBD_K_2});            // digits on Shift
  CHECK(taps(FR, 0, 0x1E) == (K{KBD_K_SHIFT, KBD_K_F6}));     // & unshifted
  CHECK(taps(FR, 0, 0x1F).empty());                       // e acute: none on a PC-1500
  CHECK(taps(FR, ALTGR, 0x27) == (K{KBD_K_SHIFT, KBD_K_EQUALS}));  // AltGr+0 is @
  CHECK(taps(FR, 0, 0x37) == (K{KBD_K_SHIFT, KBD_K_ASTERISK}));    // :
  CHECK(taps(FR, SHIFT, 0x64) == (K{KBD_K_SHIFT, KBD_K_RPAREN}));  // > on the ISO key
  CHECK(taps(FR, 0, 0x52).empty());  // the arrows don't move: held, not tapped

  // German QWERTZ: Y and Z swapped, digits plain, AltGr for brackets and @.
  const uint8_t DE = KBD_LAYOUT_DE, ES = KBD_LAYOUT_ES, BE = KBD_LAYOUT_BE;
  CHECK(taps(DE, 0, 0x1C) == K{KBD_K_Z});
  CHECK(taps(DE, 0, 0x1D) == K{KBD_K_Y});
  CHECK(taps(DE, 0, 0x1F) == K{KBD_K_2});
  CHECK(taps(DE, SHIFT, 0x24) == K{KBD_K_SLASH});
  CHECK(taps(DE, SHIFT, 0x27) == K{KBD_K_EQUALS});        // Shift+0 is =
  CHECK(taps(DE, ALTGR, 0x14) == (K{KBD_K_SHIFT, KBD_K_EQUALS}));  // AltGr+Q is @
  CHECK(taps(DE, 0, 0x2F).empty());                        // u umlaut
  CHECK(taps(DE, 0, 0x30) == K{KBD_K_PLUS});
  CHECK(taps(DE, 0, 0x38) == K{KBD_K_MINUS});

  // Spanish: letters as US, Shift+7 is /, AltGr+2 is @, n tilde is none.
  CHECK(taps(ES, 0, 0x14) == K{KBD_K_Q});
  CHECK(taps(ES, SHIFT, 0x24) == K{KBD_K_SLASH});
  CHECK(taps(ES, ALTGR, 0x1F) == (K{KBD_K_SHIFT, KBD_K_EQUALS}));
  CHECK(taps(ES, 0, 0x33).empty());
  CHECK(taps(ES, SHIFT, 0x2D) == (K{KBD_K_SHIFT, KBD_K_SLASH}));  // ?

  // Belgian AZERTY: French letters, its own symbols.
  CHECK(taps(BE, 0, 0x14) == K{KBD_K_A});
  CHECK(taps(BE, 0, 0x25) == (K{KBD_K_SHIFT, KBD_K_F1}));   // 8 key: !
  CHECK(taps(BE, 0, 0x2E) == K{KBD_K_MINUS});               // - where French has =
  CHECK(taps(BE, 0, 0x38) == K{KBD_K_EQUALS});              // = where French has !
  CHECK(taps(BE, ALTGR, 0x1F) == (K{KBD_K_SHIFT, KBD_K_EQUALS}));  // AltGr+2 is @

  // MCONF KBDLAYOUT's HID country codes to the layouts.
  CHECK(kbd_seq_layout_for_country(8) == FR);
  CHECK(kbd_seq_layout_for_country(9) == DE);
  CHECK(kbd_seq_layout_for_country(25) == ES);
  CHECK(kbd_seq_layout_for_country(2) == BE);
  CHECK(kbd_seq_layout_for_country(33) == US);
  CHECK(kbd_seq_layout_for_country(0) == US);
  CHECK(kbd_seq_country_supported(0) && kbd_seq_country_supported(33));
  CHECK(!kbd_seq_country_supported(1) && !kbd_seq_country_supported(32));  // Arabic, UK: none yet
}

void testBasicXlateChunks() {
  auto line = [](uint16_t number, std::vector<uint8_t> body) {
    body.push_back(0x0D);
    std::vector<uint8_t> l = {static_cast<uint8_t>(number >> 8), static_cast<uint8_t>(number),
                              static_cast<uint8_t>(body.size())};
    l.insert(l.end(), body.begin(), body.end());
    return l;
  };
  // line 57792 (E1C0): CSIZE, "<E1 C0>", SDSAVE (E186), TEXT; line 10: ROTATE
  std::vector<uint8_t> ours = line(0xE1C0, {0xE1, 0xC0, '"', 0xE1, 0xC0, '"', 0xE1, 0x86, 0xE1, 0xC6});
  std::vector<uint8_t> l2 = line(10, {0xE1, 0xC5});
  ours.insert(ours.end(), l2.begin(), l2.end());
  ours.push_back(0xFF);
  std::vector<uint8_t> ce150 = ours;
  ce150[3] = 0xE6, ce150[4] = 0x80;    // CSIZE
  ce150[11] = 0xE6, ce150[12] = 0x86;  // TEXT
  ce150[17] = 0xE6, ce150[18] = 0x85;  // ROTATE

  // Every cut into two chunks, one byte at a time, and two. (A load can't
  // hold back a read's only byte -- a read of 0 would end it -- so a token
  // cut across one-byte reads isn't translated; reads are file chunks or
  // whole BLE frames, and only a file's last byte, FF, comes alone.)
  std::vector<std::vector<size_t>> cuts;
  for (size_t k = 0; k <= ours.size(); k++) cuts.push_back({k});
  std::vector<size_t> ones, twos;
  for (size_t k = 1; k < ours.size(); k++) ones.push_back(k);
  for (size_t k = 2; k < ours.size(); k += 2) twos.push_back(k);
  cuts.push_back(ones);
  cuts.push_back(twos);
  for (const auto& cut : cuts) {
    auto chunks = [&](const std::vector<uint8_t>& all) {
      std::vector<std::vector<uint8_t>> out;
      size_t at = 0;
      for (size_t k : cut) {
        out.emplace_back(all.begin() + static_cast<long>(at), all.begin() + static_cast<long>(k));
        at = k;
      }
      out.emplace_back(all.begin() + static_cast<long>(at), all.end());
      return out;
    };
    std::vector<uint8_t> saved, loaded;
    basic_xlate_begin(BASIC_XLATE_SAVE, BASIC_XLATE_CE150);
    for (auto c : chunks(ours)) {
      if (c.empty()) continue;  // the ROM never writes 0 bytes
      c.resize(c.size() + 1);
      uint16_t n = basic_xlate_write(c.data(), static_cast<uint16_t>(c.size() - 1));
      saved.insert(saved.end(), c.begin(), c.begin() + n);
    }
    uint8_t last;
    if (basic_xlate_flush(&last)) saved.push_back(last);
    basic_xlate_end();
    basic_xlate_begin(BASIC_XLATE_LOAD, BASIC_XLATE_CE150);
    for (auto c : chunks(ce150)) {
      if (c.empty()) continue;  // a read of 0 is the end, below
      c.resize(c.size() + 1);
      uint16_t n = basic_xlate_read(c.data(), static_cast<uint16_t>(c.size() - 1));
      loaded.insert(loaded.end(), c.begin(), c.begin() + n);
    }
    uint8_t end[2];
    uint16_t n = basic_xlate_read(end, 0);  // the end of the file: anything held
    loaded.insert(loaded.end(), end, end + n);
    basic_xlate_end();
    CHECK(saved == ce150);
    if (cut.size() != ones.size() || cut != ones) CHECK(loaded == ours);
    else loaded = ours;
    if (saved != ce150 || loaded != ours) std::printf("  cut at %zu (%zu cuts)\n", cut[0], cut.size());
  }
}
#endif

// The CE-150 ROM, attached the way the user's emulator has one: at A000H,
// visible whatever PV is (as this module's own).
static bool attachCe150(BootedMachine& m) {
  static std::vector<uint8_t> rom = readFile("C:/Users/paulc/Documents/PC1500/CE-150.ROM");
  if (rom.size() != 0x2000) return false;
  m.bus.loadRomModule(1, rom.data(), rom.size(), 0xA000, /*requirePv=*/false, /*usePuBank=*/false);
  return true;
}

// Saving and loading a program (2026-10-01, RP2350/basic_xlate.h): files
// hold the CE-150's E68x codes; a load makes them this module's E1Cx
// unless a CE-150 is attached. And this module's E1Cx keywords hand over
// to a real CE-150's own routines once one is attached.
void testCe150CodesSaveLoadAndHandOver() {
  auto f = bleFixture("testCe150CodesSaveLoadAndHandOver");
  if (!f) return;
  auto has = [](const std::vector<uint8_t>& bytes, uint8_t hi, uint8_t lo) {
    for (size_t i = 0; i + 1 < bytes.size(); i++)
      if (bytes[i] == hi && bytes[i + 1] == lo) return true;
    return false;
  };
  auto onCard = [&](const char* name) {
    std::ifstream in(f->sdDir / name, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  CHECK(f->typeProgram("10 CSIZE 3:TEXT\n20 REM \"CSIZE\"\n"));
  std::vector<uint8_t> ours = f->program();
  CHECK(has(ours, 0xE1, 0xC0) && has(ours, 0xE1, 0xC6));
  CHECK(f->run("SDSAVE \"P.BAS\"") == 0);
  std::vector<uint8_t> file = onCard("P.BAS");
  CHECK(has(file, 0xE6, 0x80) && has(file, 0xE6, 0x86) && !has(file, 0xE1, 0xC0));
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("SDLOAD \"P.BAS\"") == 0);
  CHECK(f->program() == ours);  // no CE-150: this module's codes again
  f->connect();
  CHECK(f->run("BLSAVE \"Q.BAS\"") == 0);
  CHECK(ce158Program(f->mock->bleFiles()["Q.BAS"]) == ce158Program(file));
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("BLLOAD \"Q.BAS\"") == 0);
  CHECK(f->program() == ours);
  CHECK(f->run("BLDISC") == 0);

  // Run, no link and no CE-150: this module's CSIZE has no printer.
  f->key(pc1500::Key::Cl);
  f->key(pc1500::Key::Mode);  // PRO -> RUN
  CHECK(f->run("RUN") == 27);

  if (!attachCe150(*f->m)) {
    std::printf("SKIP: the CE-150 half of testCe150CodesSaveLoadAndHandOver -- CE-150.ROM not found.\n");
    return;
  }
  // The same program now runs the CE-150's own CSIZE (CE-150 ROM LB180: the
  // size at 79F4H, no printer needed) and TEXT -- which, with the ROM but no
  // printer here, stops at its own "printer not ready" check (LB0EB): the
  // CE-150's ERROR 78, not this module's ERROR 27.
  f->m->bus.writeME0(0x79F4, 0);
  {
    int e = f->run("RUN");
    CHECK(e == 78);
    if (e != 78) std::printf("  RUN with a CE-150: ERL %d, 79F4H %02X\n", e, f->m->bus.readME0(0x79F4));
  }
  CHECK(f->m->bus.readME0(0x79F4) == 3);
  f->m->bus.writeME0(0x79F4, 0);
  CHECK(f->run("CSIZE 5") == 0);  // typed with a CE-150 there: its own code
  CHECK(f->m->bus.readME0(0x79F4) == 5);
  // A load with a CE-150 attached keeps its codes.
  f->key(pc1500::Key::Cl);
  f->key(pc1500::Key::Mode);  // RUN -> PRO
  CHECK(f->run("NEW") == 0);
  CHECK(f->run("SDLOAD \"P.BAS\"") == 0);
  std::vector<uint8_t> loaded = f->program();
  CHECK(has(loaded, 0xE6, 0x80) && !has(loaded, 0xE1, 0xC0));
}

// GLOBE.BAS (the CE-150 program in Documents/PC1500) end to end, with its
// INPUTs replaced by fixed answers, on a machine with 26K of expansion RAM
// (16K at 0000H, 10K at 4800H): it doesn't fit the bare 3.5K. It ends by
// design on the READ past its DATA (ON ERROR GOTO 560). What the peer drew goes to
// %TEMP%/testCe150Globe/globe_lines.txt, "pen x0 y0 x1 y1" a line, to look
// at. Slow (minutes): expansion_keyword_test Globe.
void testCe150Globe() {
  std::ifstream in("C:/Users/paulc/Documents/PC1500/GLOBE.BAS.TXT");
  if (!in) {
    std::printf("SKIP: testCe150Globe -- GLOBE.BAS.TXT not found.\n");
    return;
  }
  auto f = bleFixture("testCe150Globe");
  if (!f) return;
  std::string text, line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("20 ", 0) == 0) line = "20 S=10:A=20:B=30:F=0:G=30:P=10";
    else if (line.rfind("30 ", 0) == 0) line = "30 V$=\"N\"";
    else if (line.rfind("70 ", 0) == 0) line = "70 CO$=\"Y\"";
    if (!line.empty()) text += line + "\n";
  }
  f->connect();
  CHECK(f->typeProgram(text));
  f->key(pc1500::Key::Cl);
  f->key(pc1500::Key::Mode);  // PRO -> RUN
  f->mock->clearBlePlot();
  f->m->bus.writeME0(kErlAbs, 0);
  tapKey(*f->m, pc1500::Key::Cl);
  typeText(*f->m, "RUN");
  tapKey(*f->m, pc1500::Key::Ent);
  bool idle = false;
  for (int i = 0; i < 500 && !idle; i++) idle = waitForIdle(*f->m, 20'000'000);
  CHECK(idle);
  const auto& lines = f->mock->blePlotLines();
  std::printf("  GLOBE: %zu lines in %d frames\n", lines.size(), f->mock->blePlotFrames());
  CHECK(lines.size() > 500);
  std::ofstream out(f->sdDir / "globe_lines.txt");
  for (const auto& l : lines) {
    CHECK(l.x0 >= 0 && l.x0 <= 860 && l.x1 >= 0 && l.x1 <= 860);
    out << int(l.pen) << ' ' << l.x0 << ' ' << l.y0 << ' ' << l.x1 << ' ' << l.y1 << '\n';
  }
  std::printf("  wrote %s\n", (f->sdDir / "globe_lines.txt").string().c_str());
}

// The command history (2026-10-07, MCONF HISTORY, RP2350/cmd_history.h).
// On by default, it arms the keyboard driver at boot without BLKBD (the
// hook's history-only entry: the external keyboard's window bytes aren't
// read). Commands ENTERed at the prompt are kept, a program's INPUT reply
// isn't; DEF+Up/Down browse them, DEF+Left searches; ENTER runs one, Left
// puts it up to edit, CL leaves with the line as it was, BREAK leaves too;
// HISTORY=0 gives the arrows back to ROM1.
void testCommandHistory() {
#ifndef PC1500_HAVE_EXPANSION_KEYWORDS
  std::printf("SKIP: testCommandHistory -- built without the firmware sources.\n");
#else
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.empty() || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testCommandHistory -- ROM1.BIN, rom_8800.bin and/or rom.bin not found.\n");
    return;
  }
  const uint16_t kbdLoop = static_cast<uint16_t>((expRom[0x11] << 8) | expRom[0x12]);
  const uint16_t kDriverIdle = static_cast<uint16_t>(kbdLoop + (0xE2AA - 0xE24A));
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_history");
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  m->bus.setExtRam0000Size(0x4000);
  m->bus.setExtRamExtSize(0x2800);
  m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(), 0x800);
  m->bus.expansionMock().setRootDir(sdDir);
  pc1500::ExpansionMock& mock = m->bus.expansionMock();
  auto idle = [&]() {
    for (long i = 0; i < 6'000'000; i++) {
      if (m->cpu.halted() && (m->cpu.p() == kIdleAddr || m->cpu.p() == kDriverIdle)) return true;
      stepOne(*m);
    }
    return false;
  };
  auto key = [&](pc1500::Key k) {
    tapKey(*m, k);
    for (long i = 0; i < 200'000; i++) stepOne(*m);  // a few timer wakes: the history loop's too
  };
  auto enter = [&](const std::string& text) {
    m->bus.writeME0(kErlAbs, 0);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, text);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(idle());
  };
  auto shown = [&]() {  // the history's line, as the MCU put it in the window
    std::string t;
    for (int i = 0; i < 26; i++) t += static_cast<char>(m->bus.readME0(static_cast<uint16_t>(0x8000 + i)));
    return t.substr(0, t.find_last_not_of(' ') + 1);
  };
  auto line = [&]() {  // BASIC's line, to its 0DH
    std::string t;
    for (int i = 0; i < 80; i++) {
      uint8_t c = m->bus.readME0(static_cast<uint16_t>(0x7BB0 + i));
      if (c == 0x0D) break;
      t += static_cast<char>(c);
    }
    return t;
  };
  auto number = [&](uint16_t at) {
    return (m->bus.readME0(at) << 8) | m->bus.readME0(static_cast<uint16_t>(at + 2));
  };
  auto history = [&]() { return mock.history().entries(); };
  auto mode = [&](uint8_t bit) {  // 764FH: RUN 40H, PRO 20H (NEW0 leaves it in PRO)
    for (int i = 0; i < 3 && !(m->bus.readME0(0x764F) & bit); i++) {
      key(pc1500::Key::Cl);
      key(pc1500::Key::Mode);
      CHECK(idle());
    }
    CHECK(m->bus.readME0(0x764F) & bit);
  };

  m->cpu.reset();
  for (long c = 0; !m->cpu.halted() && c < 20'000'000; c++) stepOne(*m);
  for (long i = 0; i < 4'000'000; i++) stepOne(*m);
  enter("NEW0");
  // armed, at the history-only entry: not KBD_HOOK (880EH)
  CHECK(m->bus.readME0(0x79D4) == 0x55);
  CHECK(!(m->bus.readME0(0x785B) == 0x88 && m->bus.readME0(0x785C) == 0x0E));
  mode(0x40);
  mock.history().clear();

  enter("B=3");
  enter("C=B*2");
  enter("C=B*2");  // the same again: kept once
  CHECK(history().size() == 2 && history()[0] == "C=B*2" && history()[1] == "B=3");

  // DEF+Up: the newest; Up older, Down newer; ENTER runs it
  enter("C=0");
  key(pc1500::Key::Def);
  key(pc1500::Key::Up);
  CHECK(mock.history().terminal());
  CHECK(shown() == "C=0");
  key(pc1500::Key::Up);
  CHECK(shown() == "C=B*2");
  key(pc1500::Key::Up);
  key(pc1500::Key::Up);
  CHECK(shown() == "B=3");  // the oldest: stays
  key(pc1500::Key::Down);
  key(pc1500::Key::Down);
  CHECK(shown() == "C=0");
  key(pc1500::Key::Up);
  CHECK(shown() == "C=B*2");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(idle());
  CHECK(!mock.history().terminal());
  CHECK(number(0x7910) == 0x0060);  // C = 6: it ran
  CHECK(m->bus.readME0(kErlAbs) == 0);
  CHECK(history()[0] == "C=B*2");  // and is the newest now

  // Left: up to edit, the cursor at its end; ENTER runs the edited line
  enter("C=0");
  key(pc1500::Key::Def);
  key(pc1500::Key::Up);
  key(pc1500::Key::Up);
  CHECK(shown() == "C=B*2");
  key(pc1500::Key::Left);
  CHECK(idle());
  CHECK(m->bus.readME0(0x7880) == 0x40 && line() == "C=B*2" && m->bus.readME0(0x787B) == 0x08 + 5);
  typeText(*m, "+1");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(idle());
  CHECK(number(0x7910) == 0x0070);  // C = 7
  CHECK(history()[0] == "C=B*2+1");

  // CL leaves with the line as it was, half typed, the cursor at its end
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "B=");
  key(pc1500::Key::Def);
  key(pc1500::Key::Up);
  CHECK(mock.history().terminal());
  key(pc1500::Key::Cl);
  CHECK(idle());
  CHECK(!mock.history().terminal());
  CHECK(line() == "B=" && m->bus.readME0(0x7880) == 0x40);
  typeText(*m, "9");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(idle());
  CHECK(number(0x7908) == 0x0090);  // B = 9

  // from an empty line, CL leaves it empty, and the next command is as typed
  tapKey(*m, pc1500::Key::Cl);
  CHECK(idle());
  uint8_t modeBefore = m->bus.readME0(0x7880);
  key(pc1500::Key::Def);
  key(pc1500::Key::Up);
  CHECK(mock.history().terminal());
  key(pc1500::Key::Cl);
  CHECK(idle());
  CHECK(!mock.history().terminal() && (line().empty() || line() == ">"));  // ROM1 shows its prompt
  // ... as it was: no line typed (7880H 00H), so no cursor after the ">"
  // (2026-10-08: 40H here put one there, unlike BREAK)
  CHECK(modeBefore != 0x40 && m->bus.readME0(0x7880) == modeBefore);
  enter("D=2");
  CHECK(number(0x7918) == 0x0020 && m->bus.readME0(kErlAbs) == 0);

  // DEF+Left: search -- the newest holding "B=", ENTER runs it
  key(pc1500::Key::Def);
  key(pc1500::Key::Left);
  CHECK(mock.history().terminal());
  key(pc1500::Key::B);
  key(pc1500::Key::Equals);
  CHECK(shown() == "B=> B=9");
  key(pc1500::Key::Def);
  key(pc1500::Key::Left);  // the next older
  CHECK(shown() == "B=> B=3");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(idle());
  CHECK(number(0x7908) == 0x0030);  // B = 3

  // BREAK leaves; from an empty line, the prompt again
  tapKey(*m, pc1500::Key::Cl);
  key(pc1500::Key::Def);
  key(pc1500::Key::Up);
  CHECK(mock.history().terminal());
  m->cpu.pressOnKey();
  m->bus.ioPort().setOnKeyLine(true);
  m->cpu.requestMI();
  m->bus.ioPort().setOnKeyLine(false);
  CHECK(idle());
  CHECK(!mock.history().terminal());
  CHECK(m->bus.readME0(kErlAbs) == 0);
  enter("C=1");
  CHECK(number(0x7910) == 0x0010);

  // a program's INPUT reply isn't a command; nor is a program line typed in PRO mode
  // (last: RUN clears the variables the rest uses)
  mode(0x20);
  std::string err;
  bool typed = pc1500::basic::typeBasicProgramText(m->bus, m->cpu, "10 INPUT D\n", kCyclesPerFrame,
                                                    kCyclesPerTimerTick, &err);
  if (!typed) std::printf("  typing the program: %s\n", err.c_str());
  CHECK(typed);
  mode(0x40);
  enter("RUN");
  typeText(*m, "7");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(idle());
  CHECK(number(0x7918) == 0x0070);  // D = 7
  // the typer's NEW0 (typed in PRO mode) is a command, kept since PRO mode
  // has the history too (2026-10-16); its "10 INPUT D" isn't
  CHECK(history()[0] == "RUN" && history()[1] == "NEW0" && history()[2] == "C=1");

  // PRO mode too (2026-10-16): a command is kept, a program line -- a digit
  // first, spaces skipped -- isn't, and DEF+Up browses there as well
  mode(0x20);
  enter("E=4");
  CHECK(history()[0] == "E=4");
  enter(" 20 E=5");
  CHECK(history()[0] == "E=4");
  key(pc1500::Key::Cl);
  key(pc1500::Key::Def);
  key(pc1500::Key::Up);
  CHECK(mock.history().terminal() && shown() == "E=4");
  key(pc1500::Key::Cl);
  CHECK(idle());
  CHECK(!mock.history().terminal());
  mode(0x40);

  // A command run from the history ends as if typed: SDLS's listing gets no
  // blinking block (787CH bit 0, ROM1 LE315H) at its left, as it did when
  // RUN went through ROM1's recall (2026-10-08)
  {
    auto cursor = [&]() {
      for (long i = 0; i < 3'000'000; i++) stepOne(*m);
      return std::make_tuple(m->bus.readME0(0x787C), m->bus.readME0(0x787D), m->bus.readME0(0x787E),
                             m->bus.readME0(0x787F));
    };
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "SDLS");
    tapKey(*m, pc1500::Key::Ent);
    auto typedState = cursor();
    CHECK((std::get<0>(typedState) & 0x01) == 0);
    key(pc1500::Key::Cl);
    key(pc1500::Key::Def);
    key(pc1500::Key::Up);
    CHECK(mock.history().terminal() && shown() == "SDLS");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(cursor() == typedState);
    key(pc1500::Key::Cl);
    CHECK(idle());
  }

  // HISTCLR (2026-11-10): everything forgotten, itself too (kept at ENTER,
  // before it ran); DEF+Up then has nothing, so it's ROM1's Up. An argument
  // is ERROR 1.
  CHECK(!history().empty());
  enter("HISTCLR");
  CHECK(m->bus.readME0(kErlAbs) == 0);
  CHECK(history().empty());
  key(pc1500::Key::Def);
  key(pc1500::Key::Up);
  CHECK(!mock.history().terminal());
  CHECK(idle());
  enter("HISTCLR 1");
  CHECK(m->bus.readME0(kErlAbs) == 1);
  enter("C=3");
  CHECK(history().size() == 2 && history()[0] == "C=3" && history()[1] == "HISTCLR 1");

  // HISTORY=0: DEF+Up is ROM1's Up again
  mock.setConfigValue(pc1500::ExpansionMock::kConfigHistory, 0);
  size_t kept = history().size();
  enter("C=2");
  CHECK(history().size() == kept);  // nothing kept either
  key(pc1500::Key::Def);
  key(pc1500::Key::Up);
  CHECK(!mock.history().terminal());
  CHECK(idle());
#endif
}

// HELP (2026-11-10, RP2350/help.h): a line per keyword in TERM's window --
// an exact name alone, else every name holding the query; Left/Right
// scroll, Up/Down step, CL or BREAK leave. Nothing matching shows a line.
// ECUPDATE (2026-11-19, RP2350/fw_update.h): new firmware from an update
// file. The mock checks the header and the board, "stages" a step at a time
// and counts the install; the keyword's flow is the real keywords.c's. Y
// ends in REBOOT: the PC-1500 resets and comes back.
static uint32_t ecuCrc32(const uint8_t* p, size_t n) {
  uint32_t crc = 0xFFFFFFFFu;
  while (n--) {
    crc ^= *p++;
    for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

static std::vector<uint8_t> ecuFile(uint8_t board, const std::string& version, const std::vector<uint8_t>& image,
                                    bool goodImageCrc = true) {
  std::vector<uint8_t> h(64, 0);
  const char magic[8] = {'P', 'C', '1', '5', 'E', 'C', 'U', 0x1A};
  std::copy(magic, magic + 8, h.begin());
  auto put32 = [&](size_t at, uint32_t v) {
    for (int i = 0; i < 4; i++) h[at + i] = static_cast<uint8_t>(v >> (8 * i));
  };
  h[8] = 1;   // format
  h[10] = 64; // header size
  h[12] = board;
  std::copy(version.begin(), version.end(), h.begin() + 16);
  put32(24, static_cast<uint32_t>(image.size()));
  put32(28, ecuCrc32(image.data(), image.size()) ^ (goodImageCrc ? 0u : 1u));
  put32(60, ecuCrc32(h.data(), 60));
  h.insert(h.end(), image.begin(), image.end());
  return h;
}

void testEcupdate() {
  auto f = bleFixture("testEcupdate");
  if (!f) return;
  BootedMachine& m = *f->m;
  auto put = [&](const char* name, const std::vector<uint8_t>& bytes) {
    std::ofstream out(f->sdDir / name, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  };
  const std::vector<uint8_t> image = testBytes(40000);  // three 16K steps

  // no name: the card's listing, L picks (the only file there)
  put("UP.ECU", ecuFile(1, "9.87", image));
  CHECK(f->run("ECUPDATE") == 0);
  f->key(pc1500::Key::L);
  CHECK(f->shown() == "PICO 2 W FW 9.87. PROCEED?");
  f->key(pc1500::Key::N);  // anything but Y: nothing installed, the file closed
  CHECK(f->mock->fwInstalls() == 0);
  CHECK(!f->mock->fwFileOpen());

  CHECK(f->run("ECUPDATE \"NONE.ECU\"") == 0);
  CHECK(f->shown() == "ECUPDATE: NO SUCH FILE");
  f->key(pc1500::Key::Ent);
  put("JUNK.ECU", testBytes(500));
  CHECK(f->run("ECUPDATE \"JUNK.ECU\"") == 0);
  CHECK(f->shown() == "ECUPDATE: NOT AN UPDATE");
  f->key(pc1500::Key::Ent);
  put("CARD.ECU", ecuFile(3, "9.87", image));
  CHECK(f->run("ECUPDATE \"CARD.ECU\"") == 0);  // this is the Pico 2 W dongle
  CHECK(f->shown() == "ECUPDATE: FOR CARD");
  f->key(pc1500::Key::Ent);

  // a bad image: found out once it's all staged, and nothing installed
  put("BAD.ECU", ecuFile(1, "9.87", image, false));
  CHECK(f->run("ECUPDATE \"BAD.ECU\"") == 0);
  CHECK(f->shown() == "PICO 2 W FW 9.87. PROCEED?");
  f->key(pc1500::Key::Y);
  CHECK(f->shown() == "ECUPDATE: BAD CRC");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->fwInstalls() == 0);

  // BREAK while staging (a bigger image: many steps): stopped, nothing installed
  put("BIG.ECU", ecuFile(1, "9.87", testBytes(400000)));
  CHECK(f->run("ECUPDATE \"BIG.ECU\"") == 0);
  tapKey(m, pc1500::Key::Y);
  for (long i = 0; i < 100'000; i++) stepOne(m);
  m.cpu.pressOnKey();
  m.bus.ioPort().setOnKeyLine(true);
  m.cpu.requestMI();
  m.bus.ioPort().setOnKeyLine(false);
  CHECK(waitForIdle(m, 20'000'000));
  CHECK(f->shown() == "ECUPDATE: STOPPED");
  f->key(pc1500::Key::Ent);
  CHECK(f->mock->fwInstalls() == 0);
  CHECK(!f->mock->fwFileOpen());

  // Y: staged in steps, installed, and the PC-1500 reset by the REBOOT
  CHECK(f->run("ECUPDATE \"UP.ECU\"") == 0);
  tapKey(m, pc1500::Key::Y);
  CHECK(waitForIdle(m, 60'000'000));
  CHECK(f->mock->fwInstalls() == 1);
  CHECK(f->mock->fwInstalledVersion() == "9.87");
  CHECK(f->run("A=7*6") == 0);  // BASIC back after the reset

  // the card's own name on its prompt
  auto c = bleFixture("testEcupdateCard", 0, 0x2800, false, true);
  if (!c) return;
  {
    std::ofstream out(c->sdDir / "CARD.ECU", std::ios::binary);
    std::vector<uint8_t> bytes = ecuFile(3, "1.01", image);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  CHECK(c->run("ECUPDATE \"CARD.ECU\"") == 0);
  CHECK(c->shown() == "CARD FW 1.01. PROCEED?");
  c->key(pc1500::Key::N);
  CHECK(c->mock->fwInstalls() == 0);
}

// STSAVE ALL (2026-11-19): on the card, the four other banks and each
// bank's BASIC pointers too; STLOAD restores what the save holds -- an ALL
// save's banks, and the bank that was in. Plain STSAVE leaves the banks
// alone, and ALL is ERROR 1 where there are no banks.
void testStsaveAllBanks() {
  auto f = bleFixture("testStsaveAllBanks", 0, 0x2800, false, true);
  if (!f) return;
  pc1500::Bus& bus = f->m->bus;
  using Mock = pc1500::ExpansionMock;
  auto poke = [&](int bank, uint8_t v) {  // 3F00H of a bank, out of BASIC's way
    uint8_t was = f->mock->cardV();
    f->mock->setCardV(static_cast<uint8_t>(Mock::cardVForBank(bank)));
    bus.writeME0(0x3F00, v);
    bus.writeME0(0x3FFF, static_cast<uint8_t>(v ^ 0xFF));
    f->mock->setCardV(was);
  };
  auto peek = [&](int bank) {
    uint8_t was = f->mock->cardV();
    f->mock->setCardV(static_cast<uint8_t>(Mock::cardVForBank(bank)));
    uint16_t v = static_cast<uint16_t>(bus.readME0(0x3F00) << 8 | bus.readME0(0x3FFF));
    f->mock->setCardV(was);
    return v;
  };
  auto want = [](uint8_t v) { return static_cast<uint16_t>(v << 8 | (v ^ 0xFF)); };

  for (int b = 0; b < 5; b++) poke(b, static_cast<uint8_t>(0x10 + b));
  std::array<std::array<uint8_t, 4>, Mock::kCardBankCount> ptrs{};
  for (int b = 0; b < 5; b++) ptrs[b] = {0x00, 0xC5, static_cast<uint8_t>(0x10 + b), 0x00};
  f->mock->setBankPtrs(ptrs);
  CHECK(f->run("STSAVE ALL") == 0);
  CHECK(Mock::cardBankForV(f->mock->cardV()) == 0);  // the bank that was in, back
  for (int b = 0; b < 5; b++) poke(b, 0xEE);
  auto other = ptrs;
  for (auto& p : other) p = {0xFF, 0xFF, 0xFF, 0xFF};
  f->mock->setBankPtrs(other);
  CHECK(f->run("STLOAD") == 0);
  for (int b = 0; b < 5; b++) CHECK(peek(b) == want(static_cast<uint8_t>(0x10 + b)));
  CHECK(f->mock->bankPtrs() == ptrs);
  CHECK(Mock::cardBankForV(f->mock->cardV()) == 0);

  // saved with bank 2 in: STLOAD from bank 0 ends with bank 2 in
  f->mock->setCardV(static_cast<uint8_t>(Mock::cardVForBank(2)));
  CHECK(f->run("STSAVE ALL") == 0);
  CHECK(Mock::cardBankForV(f->mock->cardV()) == 2);
  poke(4, 0x99);
  f->mock->setCardV(0);
  CHECK(f->run("STLOAD") == 0);
  CHECK(Mock::cardBankForV(f->mock->cardV()) == 2);
  CHECK(peek(4) == want(0x14));
  f->mock->setCardV(0);

  // plain STSAVE: 0000H-7FFFH only, the other banks left as they are
  CHECK(f->run("STSAVE") == 0);
  poke(3, 0x55);
  CHECK(f->run("STLOAD") == 0);
  CHECK(peek(3) == want(0x55));
  CHECK(f->run("STSAVE ALLX") == 1);

  auto d = bleFixture("testStsaveAllDongle");  // no banks
  if (!d) return;
  CHECK(d->run("STSAVE ALL") == 1);
}

void testHelp() {
#ifndef PC1500_HAVE_EXPANSION_KEYWORDS
  std::printf("SKIP: testHelp -- built without the firmware sources.\n");
#else
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.empty() || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testHelp -- ROM1.BIN, rom_8800.bin and/or rom.bin not found.\n");
    return;
  }
  const uint16_t kbdLoop = static_cast<uint16_t>((expRom[0x11] << 8) | expRom[0x12]);
  const uint16_t kDriverIdle = static_cast<uint16_t>(kbdLoop + (0xE2AA - 0xE24A));
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_help");
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  m->bus.setExtRam0000Size(0x4000);
  m->bus.setExtRamExtSize(0x2800);
  m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(), 0x800);
  m->bus.expansionMock().setRootDir(sdDir);
  auto idle = [&]() {
    for (long i = 0; i < 6'000'000; i++) {
      if (m->cpu.halted() && (m->cpu.p() == kIdleAddr || m->cpu.p() == kDriverIdle)) return true;
      stepOne(*m);
    }
    return false;
  };
  auto key = [&](pc1500::Key k) {
    tapKey(*m, k);
    for (long i = 0; i < 200'000; i++) stepOne(*m);
  };
  auto enter = [&](const std::string& text) {
    m->bus.writeME0(kErlAbs, 0);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, text);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(idle());
  };
  auto help = [&](const std::string& text) {  // HELP ..., up to its viewer
    m->bus.writeME0(kErlAbs, 0);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, text);
    tapKey(*m, pc1500::Key::Ent);
    for (long i = 0; i < 3'000'000 && !help_terminal(); i++) stepOne(*m);
    for (long i = 0; i < 200'000; i++) stepOne(*m);  // its first line drawn
    return help_terminal();
  };
  auto shown = [&]() {  // TERM's line, as the MCU put it in the window ([ ] as the ROM's B0H/B1H)
    std::string t;
    for (int i = 0; i < 26; i++) {
      uint8_t c = m->bus.readME0(static_cast<uint16_t>(0x8000 + i));
      t += c == 0xB0 ? '[' : c == 0xB1 ? ']' : c == 0xB2 ? '\'' : static_cast<char>(c);
    }
    return t.substr(0, t.find_last_not_of(' ') + 1);
  };
  auto glyph = [&](int at) {  // the 5 dot columns the LCD shows for character `at`
    pc1500::Lcd lcd;
    auto read = [&](uint16_t a) { return m->bus.readME0(a); };
    std::vector<uint8_t> cols;
    for (int c = 0; c < 5; c++) cols.push_back(lcd.columnBits(at * 6 + c, true, read));
    return cols;
  };

  m->cpu.reset();
  for (long c = 0; !m->cpu.halted() && c < 20'000'000; c++) stepOne(*m);
  for (long i = 0; i < 4'000'000; i++) stepOne(*m);
  enter("NEW0");
  for (int i = 0; i < 3 && !(m->bus.readME0(0x764F) & 0x40); i++) {  // RUN mode
    key(pc1500::Key::Cl);
    key(pc1500::Key::Mode);
    CHECK(idle());
  }

  // an exact name: its line alone, scrolled with Left/Right; CL leaves
  const uint8_t font785D = m->bus.readME0(0x785D), font785E = m->bus.readME0(0x785E);
  CHECK(help("HELP SDLOAD"));
  CHECK(shown() == "SDLOAD [M] [name$[,addr]]:");
  // [ and ] drawn from the ROM's glyphs (TERM_GLYPHS), not ROM1's square root and pi
  CHECK(glyph(7) == std::vector<uint8_t>({0x00, 0x7F, 0x41, 0x41, 0x00}));
  CHECK(glyph(9) == std::vector<uint8_t>({0x00, 0x41, 0x41, 0x7F, 0x00}));
  CHECK(m->bus.readME0(0x785D) == 0x00 && m->bus.readME0(0x785E) == 0x9F);
  key(pc1500::Key::Right);
  CHECK(shown() == "DLOAD [M] [name$[,addr]]:");
  key(pc1500::Key::Left);
  key(pc1500::Key::Left);  // already at its start
  CHECK(shown() == "SDLOAD [M] [name$[,addr]]:");
  key(pc1500::Key::Down);  // nothing more
  CHECK(shown() == "SDLOAD [M] [name$[,addr]]:");
  key(pc1500::Key::Cl);
  CHECK(idle());
  CHECK(m->bus.readME0(0x785D) == font785D && m->bus.readME0(0x785E) == font785E);  // ROM1's font back
  CHECK(!help_terminal());
  CHECK(m->bus.readME0(kErlAbs) == 0);

  // an apostrophe: the ROM's glyph too (ROM1's 27H is a box)
  CHECK(help("HELP SSHKEY"));
  CHECK(shown() == "SSHKEY: the dongle's publi");
  CHECK(m->bus.readME0(0x8000 + 18) == 0xB2);
  CHECK(glyph(18) == std::vector<uint8_t>({0x00, 0x0B, 0x07, 0x00, 0x00}));
  key(pc1500::Key::Cl);
  CHECK(idle());

  // a BASIC keyword typed (tokenized) is found by its name too
  CHECK(help("HELP PRINT"));
  CHECK(shown() == "PRINT [v[;/,v...]] / PRINT");
  key(pc1500::Key::Cl);
  CHECK(idle());

  // an exact name, then the names starting with it (2026-11-16)
  CHECK(help("HELP MLOG"));
  CHECK(shown() == "MLOG [VIEW/VERBOSE/QUIET/C");
  key(pc1500::Key::Down);
  CHECK(shown() == "MLOGMSG s$: writes s$ into");
  key(pc1500::Key::Cl);
  CHECK(idle());

  // part of a name: every name holding it, Up/Down; BREAK leaves
  CHECK(help("HELP LOAD"));
  CHECK(shown() == "BLLOAD [M] [name$[,addr]]:");
  key(pc1500::Key::Down);
  CHECK(shown() == "CLOAD [\"name\"] / CLOAD? [\"");
  key(pc1500::Key::Down);
  CHECK(shown() == "FNLOAD: brings back the re");
  key(pc1500::Key::Up);
  CHECK(shown() == "CLOAD [\"name\"] / CLOAD? [\"");
  m->cpu.pressOnKey();
  m->bus.ioPort().setOnKeyLine(true);
  m->cpu.requestMI();
  m->bus.ioPort().setOnKeyLine(false);
  CHECK(idle());
  CHECK(!help_terminal());
  CHECK(m->bus.readME0(kErlAbs) == 0);

  // nothing matches: a line saying so, no viewer
  CHECK(!help("HELP QQQ"));
  key(pc1500::Key::Cl);
  CHECK(idle());
  CHECK(m->bus.readME0(kErlAbs) == 0);

  // MLOG VIEW, in the same viewer (2026-11-18): the mock has no log, just its count
  CHECK(help("MLOG VIEW"));
  CHECK(shown() == "0 ENTRIES");
  key(pc1500::Key::Cl);
  CHECK(idle());
  CHECK(!help_terminal());
  CHECK(m->bus.readME0(kErlAbs) == 0);

  // still a working machine afterwards
  enter("C=5");
  CHECK(m->bus.readME0(kErlAbs) == 0);
  CHECK(((m->bus.readME0(0x7910) << 8) | m->bus.readME0(0x7912)) == 0x0050);
#endif
}

// STAGE RAM run with the command history on and MCONF SLEEPWAIT 0 under the
// sleep model, typed and recalled (2026-10-30: ERROR 1 on the dongle), for
// DORMANT and for POWMAN after a second. After a POWMAN wake the MCU's
// image has lost the keyboard loop, so the refresh must put it back, or
// history is gone (ROM1's own loop). SLEEPTRACE=1 prints the commands,
// sleeps and wakes.
void testHistoryStageSleep() {
#ifndef PC1500_HAVE_EXPANSION_KEYWORDS
  std::printf("SKIP: testHistoryStageSleep -- built without the firmware sources.\n");
#else
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.empty() || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testHistoryStageSleep -- ROM1.BIN, rom_8800.bin and/or rom.bin not found.\n");
    return;
  }
  const uint16_t kbdLoop = static_cast<uint16_t>((expRom[0x11] << 8) | expRom[0x12]);
  const uint16_t kDriverIdle = static_cast<uint16_t>(kbdLoop + (0xE2AA - 0xE24A));
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_history_stage");
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  m->bus.setExtRam0000Size(0x4000);
  m->bus.setExtRamExtSize(0x2800);
  m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(), 0x800);
  m->bus.expansionMock().setRootDir(sdDir);
  pc1500::ExpansionMock& mock = m->bus.expansionMock();
  auto idle = [&]() {
    for (long i = 0; i < 60'000'000; i++) {
      if (m->cpu.halted() && (m->cpu.p() == kIdleAddr || m->cpu.p() == kDriverIdle)) return true;
      stepOne(*m);
    }
    return false;
  };
  auto key = [&](pc1500::Key k) {
    tapKey(*m, k);
    for (long i = 0; i < 200'000; i++) stepOne(*m);
  };
  auto wait = [&](long cycles) { for (long i = 0; i < cycles; i++) stepOne(*m); };
  auto enter = [&](const std::string& text) {
    m->bus.writeME0(kErlAbs, 0);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, text);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(idle());
  };
  m->cpu.reset();
  for (long c = 0; !m->cpu.halted() && c < 20'000'000; c++) stepOne(*m);
  for (long i = 0; i < 4'000'000; i++) stepOne(*m);
  enter("NEW0");
  CHECK(m->bus.readME0(0x79D4) == 0x55);
  enter("STAGE RAM");
  key(pc1500::Key::Ent);
  CHECK(idle());
  CHECK(mock.romStagedVerified());
  for (uint16_t delay : {static_cast<uint16_t>(0xFFFF), static_cast<uint16_t>(1)}) {
    mock.setConfigValue(pc1500::ExpansionMock::kConfigSleepWait, 0);
    mock.setConfigValue(pc1500::ExpansionMock::kConfigPowmanDelay, delay);
    mock.setSleepEmulation(true);
    wait(2'000'000);
    std::printf("ST --- POWMANDELAY %d: STAGE RAM typed\n", delay == 0xFFFF ? -1 : delay);
    enter("STAGE RAM");
    CHECK(m->bus.readME0(kErlAbs) == 0);
    key(pc1500::Key::Ent);
    CHECK(idle());
    CHECK(m->bus.readME0(kbdLoop) == m->bus.readME0(0xE24A));  // rom.asm KBD_ENTRY: the loop's there
    wait(2'000'000);
    std::printf("ST --- POWMANDELAY %d: STAGE RAM recalled\n", delay == 0xFFFF ? -1 : delay);
    m->bus.writeME0(kErlAbs, 0);
    key(pc1500::Key::Cl);
    key(pc1500::Key::Def);
    key(pc1500::Key::Up);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(idle());
    CHECK(m->bus.readME0(kErlAbs) == 0);
    key(pc1500::Key::Ent);
    CHECK(idle());
    CHECK(m->bus.readME0(kbdLoop) == m->bus.readME0(0xE24A));
    CHECK(mock.history().entries().size() >= 2 && mock.history().entries()[0] == "STAGE RAM");
    if (delay == 1) CHECK(mock.powmanCount() >= 1);
    if (delay == 1) {
      // A long line recalled and run (2026-10-31, ERROR 1 on the dongle,
      // typed it worked): the session's DONE, then ROM1 drawing the line,
      // then the keyword's wake -- past the history floor, into the sleep's
      // deaf entry. Typed first, then recalled.
      std::printf("ST --- MCONF POWMANDELAY=-1 typed\n");
      wait(4'000'000);
      enter("MCONF POWMANDELAY=-1");
      CHECK(m->bus.readME0(kErlAbs) == 0);
      CHECK(mock.configValue(pc1500::ExpansionMock::kConfigPowmanDelay) == 0xFFFF);
      mock.setConfigValue(pc1500::ExpansionMock::kConfigPowmanDelay, 1);
      std::printf("ST --- MCONF POWMANDELAY=-1 recalled\n");
      enter("MCONF");
      key(pc1500::Key::Cl);
      wait(4'000'000);
      m->bus.writeME0(kErlAbs, 0);
      key(pc1500::Key::Cl);
      key(pc1500::Key::Def);
      key(pc1500::Key::Up);
      key(pc1500::Key::Up);
      tapKey(*m, pc1500::Key::Ent);
      CHECK(idle());
      CHECK(m->bus.readME0(kErlAbs) == 0);
      CHECK(mock.configValue(pc1500::ExpansionMock::kConfigPowmanDelay) == 0xFFFF);
    }
    mock.setSleepEmulation(false);
  }
#endif
}

// Power-on with the dongle's own settings (2026-11-01: on the dongle,
// STAGE and MCONF gave ERROR 1, and history was gone after a power-on):
// SLEEPWAIT 0, AUTOSTAGE 1, HISTORY 1, the sleep model on from the start,
// for each POWMANDELAY. The boot hook stages and arms history; then plain
// STAGE, a keyword typed and recalled, STAGE RAM, and a second power-on
// that must arm history again -- each after the MCU has gone to sleep.
void testPowerOnSleepConfigs() {
#ifndef PC1500_HAVE_EXPANSION_KEYWORDS
  std::printf("SKIP: testPowerOnSleepConfigs -- built without the firmware sources.\n");
#else
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.empty() || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testPowerOnSleepConfigs -- ROM1.BIN, rom_8800.bin and/or rom.bin not found.\n");
    return;
  }
  const uint16_t kbdLoop = static_cast<uint16_t>((expRom[0x11] << 8) | expRom[0x12]);
  const uint16_t kDriverIdle = static_cast<uint16_t>(kbdLoop + (0xE2AA - 0xE24A));
  for (uint16_t delay : {static_cast<uint16_t>(0xFFFF), static_cast<uint16_t>(0), static_cast<uint16_t>(1)}) {
    const int d = delay == 0xFFFF ? -1 : delay;
    fs::path sdDir = makeTempTestDir("expansion_keyword_test_poweron_sleep");
    auto m = std::make_unique<BootedMachine>();
    m->bus.ioPort().useManualRtcClock();
    m->bus.loadME0(0xC000, rom.data(), rom.size());
    m->bus.setExtRam0000Size(0x4000);
    m->bus.setExtRamExtSize(0x2800);
    m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                               /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                               /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(), 0x800);
    m->bus.expansionMock().setRootDir(sdDir);
    pc1500::ExpansionMock& mock = m->bus.expansionMock();
    mock.setConfigValue(pc1500::ExpansionMock::kConfigSleepWait, 0);
    mock.setConfigValue(pc1500::ExpansionMock::kConfigAutostage, 1);
    mock.setConfigValue(pc1500::ExpansionMock::kConfigHistory, 1);
    mock.setConfigValue(pc1500::ExpansionMock::kConfigBlkbd, 0);
    mock.setConfigValue(pc1500::ExpansionMock::kConfigPowmanDelay, delay);
    mock.setSleepEmulation(true);
    auto idle = [&]() {
      for (long i = 0; i < 60'000'000; i++) {
        if (m->cpu.halted() && (m->cpu.p() == kIdleAddr || m->cpu.p() == kDriverIdle)) return true;
        stepOne(*m);
      }
      return false;
    };
    auto key = [&](pc1500::Key k) {
      tapKey(*m, k);
      for (long i = 0; i < 200'000; i++) stepOne(*m);
    };
    auto wait = [&](long cycles) { for (long i = 0; i < cycles; i++) stepOne(*m); };
    auto enter = [&](const std::string& text) {
      m->bus.writeME0(kErlAbs, 0);
      tapKey(*m, pc1500::Key::Cl);
      typeText(*m, text);
      tapKey(*m, pc1500::Key::Ent);
      CHECK(idle());
    };
    auto recall = [&]() {  // the last line, from history
      m->bus.writeME0(kErlAbs, 0);
      key(pc1500::Key::Cl);
      key(pc1500::Key::Def);
      key(pc1500::Key::Up);
      tapKey(*m, pc1500::Key::Ent);
      CHECK(idle());
    };
    auto powerOn = [&](bool keepStaged) {  // the MCU's cold boot with the PC-1500's
      mock.simulateColdBoot(keepStaged);
      m->cpu.reset();
      for (long c = 0; !m->cpu.halted() && c < 20'000'000; c++) stepOne(*m);
      for (long i = 0; i < 4'000'000; i++) stepOne(*m);
      enter("NEW0");
    };
    auto erl = [&]() { return m->bus.readME0(kErlAbs); };
    auto mode = [&](uint8_t bit) {  // 764FH: 40H RUN, 20H PRO -- MODE toggles them
      for (int i = 0; i < 3 && !(m->bus.readME0(0x764F) & bit); i++) key(pc1500::Key::Mode);
      CHECK((m->bus.readME0(0x764F) & bit) != 0);
    };

    std::printf("ST --- POWMANDELAY %d: power-on\n", d);
    powerOn(false);
    CHECK(mock.romStagedVerified());
    CHECK(m->bus.readME0(0x79D4) == 0x55);
    if (m->bus.readME0(0x79D4) != 0x55) std::printf("  POWMANDELAY %d: history not armed at power-on\n", d);
    wait(2'000'000);

    std::printf("ST --- POWMANDELAY %d: STAGE\n", d);
    enter("STAGE");
    CHECK(erl() == 0);
    if (erl() != 0) std::printf("  POWMANDELAY %d: STAGE -> ERROR %u\n", d, (unsigned)erl());
    key(pc1500::Key::Ent);
    CHECK(idle());
    wait(2'000'000);

    std::printf("ST --- POWMANDELAY %d: MLOGMSG typed\n", d);
    enter("MLOGMSG \"T\"");
    CHECK(erl() == 0);
    CHECK(mock.lastUserLogMessage() == "T");
    wait(2'000'000);

    std::printf("ST --- POWMANDELAY %d: MLOGMSG recalled\n", d);
    recall();
    CHECK(erl() == 0);
    CHECK(mock.lastUserLogMessage() == "T");
    if (erl() != 0 || mock.lastUserLogMessage() != "T")
      std::printf("  POWMANDELAY %d: recalled MLOGMSG -> ERROR %u, \"%s\"\n", d, (unsigned)erl(),
                  mock.lastUserLogMessage().c_str());
    wait(2'000'000);

    std::printf("ST --- POWMANDELAY %d: STAGE RAM\n", d);
    enter("STAGE RAM");
    CHECK(erl() == 0);
    key(pc1500::Key::Ent);
    CHECK(idle());
    CHECK(mock.romStagedVerified());
    wait(2'000'000);

    std::printf("ST --- POWMANDELAY %d: power-on again\n", d);
    powerOn(false);
    CHECK(mock.romStagedVerified());
    CHECK(m->bus.readME0(0x79D4) == 0x55);
    if (m->bus.readME0(0x79D4) != 0x55) std::printf("  POWMANDELAY %d: history not armed at 2nd power-on\n", d);
    wait(2'000'000);
    enter("MLOGMSG \"U\"");
    CHECK(erl() == 0);
    wait(2'000'000);
    recall();
    CHECK(erl() == 0);
    CHECK(mock.lastUserLogMessage() == "U");
    if (delay != 0xFFFF) CHECK(mock.powmanCount() >= 1);

    // The GreenPAKs and SRAM kept powered through it (seen on the dongle):
    // the boot hook finds the copy staged and only arms history.
    std::printf("ST --- POWMANDELAY %d: power-on, the stage kept\n", d);
    powerOn(true);
    CHECK(mock.romStagedVerified());
    CHECK(m->bus.readME0(0x79D4) == 0x55);
    if (m->bus.readME0(0x79D4) != 0x55) std::printf("  POWMANDELAY %d: history not armed, stage kept\n", d);
    wait(2'000'000);

    // Keywords back to back in a program: SLEEPWAIT 0 sends the MCU to
    // sleep straight after each one's DONE, so the next one's first write
    // lands in DORMANT's deaf entry and is lost (EC_WAKE's next write must
    // wake it), or in POWMAN's preparing, which it calls off.
    std::printf("ST --- POWMANDELAY %d: program\n", d);
    int deafBefore = mock.deafWrites();
    int cancelsBefore = mock.powmanCancels();
    enter("10 FOR I=1 TO 20");
    enter("20 A$=STR$ I:MLOGMSG A$");
    enter("30 NEXT I");
    key(pc1500::Key::Mode);  // PRO -> RUN mode; RUN in PRO mode is ERROR 26
    enter("RUN");
    CHECK(erl() == 0);
    CHECK(mock.lastUserLogMessage() == "20");
    if (erl() != 0 || mock.lastUserLogMessage() != "20")
      std::printf("  POWMANDELAY %d: program -> ERROR %u, last \"%s\"\n", d, (unsigned)erl(),
                  mock.lastUserLogMessage().c_str());
    std::printf("  POWMANDELAY %d: program: %d writes lost going to sleep, %d POWMAN cancels\n", d,
                mock.deafWrites() - deafBefore, mock.powmanCancels() - cancelsBefore);
    if (d != 0) CHECK(mock.deafWrites() > deafBefore);  // the case is really exercised

    // ...and with a longer way into sleep (DORMANT's deaf entry, POWMAN's
    // preparing: 150 ms), so the wake's first few writes are all lost.
    std::printf("ST --- POWMANDELAY %d: program, 150 ms into sleep\n", d);
    enter("MLOGMSG \"X\"");  // so "20" below is this run's
    CHECK(mock.lastUserLogMessage() == "X");
    wait(2'000'000);
    mock.setSleepEntryDeaf(195000);
    mock.setPowmanPrepare(195000);
    deafBefore = mock.deafWrites();
    cancelsBefore = mock.powmanCancels();
    m->bus.writeME0(kErlAbs, 0);
    enter("RUN");
    CHECK(erl() == 0);
    CHECK(mock.lastUserLogMessage() == "20");
    if (erl() != 0 || mock.lastUserLogMessage() != "20")
      std::printf("  POWMANDELAY %d: program, 150 ms -> ERROR %u, last \"%s\"\n", d, (unsigned)erl(),
                  mock.lastUserLogMessage().c_str());
    std::printf("  POWMANDELAY %d: program, 150 ms: %d writes lost going to sleep, %d POWMAN cancels\n", d,
                mock.deafWrites() - deafBefore, mock.powmanCancels() - cancelsBefore);
    if (d == 0) CHECK(mock.powmanCancels() > cancelsBefore);  // a write in every POWMAN's preparing
    mock.setSleepEntryDeaf(pc1500::ExpansionMock::kSleepEntryDeafCycles);

    // SDOPEN channels through it all: a program writes ten values, another
    // reads them back, a sleep (or a called-off POWMAN) between every two
    // keywords -- a cancelled POWMAN had closed the channels and left them
    // closed (2026-11-01, the independent review).
    // POWMAN's preparing still 150 ms long, so its sleeps are called off.
    std::printf("ST --- POWMANDELAY %d: channels across sleeps\n", d);
    cancelsBefore = mock.powmanCancels();
    mode(0x20);  // PRO, to type it
    enter("NEW");
    enter("10 SDOPEN \"P.SDF\" FOR W AS 1");
    enter("20 FOR I=1 TO 10:SDPRINT #1,I:NEXT I");
    enter("30 SDCLOSE 1:SDOPEN \"P.SDF\" AS 2:S=0");
    enter("40 FOR I=1 TO 10:SDINPUT #2,A:S=S+A:NEXT I");
    enter("50 SDCLOSE 2:A$=STR$ S:MLOGMSG A$");
    mode(0x40);
    enter("RUN");
    CHECK(erl() == 0);
    CHECK(mock.lastUserLogMessage() == "55");
    if (erl() != 0 || mock.lastUserLogMessage() != "55")
      std::printf("  POWMANDELAY %d: channels -> ERROR %u, last \"%s\"\n", d, (unsigned)erl(),
                  mock.lastUserLogMessage().c_str());
    std::printf("  POWMANDELAY %d: channels: %d POWMAN cancels\n", d, mock.powmanCancels() - cancelsBefore);
    if (d == 0) CHECK(mock.powmanCancels() > cancelsBefore);

    // The first dongle's floating bus (2026-11-01): not one value -- bit 7
    // follows A0 at 8000H-8003H, 253 at the status cell.
    std::printf("ST --- POWMANDELAY %d: program, the first dongle's floating bus\n", d);
    mock.setAsleepPattern([](size_t off) -> uint8_t { return off < 4 ? ((off & 1) ? 0xE5 : 0x65) : 0xFD; });
    m->bus.writeME0(kErlAbs, 0);
    enter("RUN");
    CHECK(erl() == 0);
    CHECK(mock.lastUserLogMessage() == "55");
    mock.setAsleepPattern(nullptr);
    mock.setPowmanPrepare(pc1500::ExpansionMock::kPowmanPrepareCycles);

    // A late BUSY stamp (its DMA reading flash while core1 wrote the log,
    // until 2026-11-01): the ROM reads the wake's READY as the keyword's
    // answer -- ERROR 1. The firmware's stamp is in RAM now; this keeps the
    // mock able to show the fault.
    std::printf("ST --- POWMANDELAY %d: a late BUSY stamp\n", d);
    mock.setStampDelay(26000);  // 20 ms, a flash sector erase
    enter("MLOGMSG \"LATE\"");
    CHECK(erl() == 1);
    mock.setStampDelay(0);
    wait(2'000'000);
    enter("MLOGMSG \"ON TIME\"");
    CHECK(erl() == 0);
    CHECK(mock.lastUserLogMessage() == "ON TIME");
    mock.setSleepEmulation(false);
  }
#endif
}

// The external keyboard's driver (2026-10-04). With MCONF BLKBD=1 the boot
// hook copies ROM1's keyboard wait loop to the MCU, which patches it into
// the ROM image at KBD_LOOP (RP2350/kbd_seq.c kbd_loop_install(), in the
// mock), and arms the base ROM's keyboard hook (79D4H = 55H, vector
// 785BH/785CH = KBD_HOOK at 880EH). The firmware's key sequencer (also in
// the mock) then types: the real keyboard still works through the driver,
// and the sequencer's keys reach BASIC as the same matrix keys -- letters,
// digits, shifted symbols (a Shift tap first), ENTER -- and its ON is a
// BREAK, here stopping a program waiting at INPUT. OFF goes through the
// loop's own power-off, so the hook is still there after ON. And with
// AUTOSTAGE=1 too, the loop is in place before staging, so the SRAM copy
// has it.
void testExternalKeyboardDriver() {
#ifndef PC1500_HAVE_EXPANSION_KEYWORDS
  std::printf("SKIP: testExternalKeyboardDriver -- built without the firmware sources.\n");
#else
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.empty() || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testExternalKeyboardDriver -- ROM1.BIN, rom_8800.bin and/or rom.bin not found.\n");
    return;
  }
  // The address the loop's own idle HLT returns to (ROM1 E2AAH, where BASIC
  // waits for a key) once it's copied to KBD_LOOP: KBD_HOOK (880EH) jumps
  // to KBD_ENTRY, whose own jump goes to KBD_LOOP.
  const uint16_t kbdEntry = static_cast<uint16_t>((expRom[0x0F] << 8) | expRom[0x10]);
  const uint16_t kbdLoop = static_cast<uint16_t>((expRom[0x11] << 8) | expRom[0x12]);
  const uint16_t kDriverIdle = static_cast<uint16_t>(kbdLoop + (0xE2AA - 0xE24A));
  CHECK(kbdEntry >= 0x8800 && kbdLoop >= 0x8800);

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_kbd");
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  m->bus.setExtRam0000Size(0x4000);
  m->bus.setExtRamExtSize(0x2800);
  m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(),
                             0x800);
  m->bus.expansionMock().setRootDir(sdDir);
  pc1500::ExpansionMock& mock = m->bus.expansionMock();

  auto idle = [&]() {
    for (long i = 0; i < 4'000'000; i++) {
      if (m->cpu.halted() && (m->cpu.p() == kIdleAddr || m->cpu.p() == kDriverIdle)) return true;
      stepOne(*m);
    }
    return false;
  };
  auto resetAndBoot = [&]() {
    m->cpu.reset();
    for (long c = 0; !m->cpu.halted() && c < 20'000'000; c++) stepOne(*m);
    for (long i = 0; i < 4'000'000; i++) stepOne(*m);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "NEW0");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(idle());
  };
  auto armed = [&]() {
    return m->bus.readME0(0x79D4) == 0x55 && m->bus.readME0(0x785B) == 0x88 && m->bus.readME0(0x785C) == 0x0E;
  };
  auto external = [&](const std::string& text) {  // types it, then waits for BASIC
    for (char c : text) CHECK(mock.kbdChar(c));
    for (long i = 0; i < 40'000'000 && mock.kbdBusy(); i++) stepOne(*m);
    CHECK(!mock.kbdBusy());
    return idle();
  };
  auto number = [&](uint16_t at) {  // exponent, then the first mantissa byte
    return (m->bus.readME0(at) << 8) | m->bus.readME0(static_cast<uint16_t>(at + 2));
  };

  // BLKBD defaults to 0: no driver (with the command history off too --
  // MCONF HISTORY, on by default, arms it on its own: testCommandHistory).
  mock.setConfigValue(pc1500::ExpansionMock::kConfigHistory, 0);
  resetAndBoot();
  CHECK(m->bus.readME0(0x79D4) == 0x00);
  CHECK(m->bus.readME0(kbdLoop) != rom[0xE24A - 0xC000]);

  mock.setConfigValue(pc1500::ExpansionMock::kConfigBlkbd, 1);
  resetAndBoot();
  CHECK(armed());
  CHECK(m->bus.readME0(kbdLoop) == rom[0xE24A - 0xC000]);

  // The real keyboard, through the driver.
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "A=12+3");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(idle());
  CHECK(m->cpu.p() == kDriverIdle);
  CHECK(number(0x7900) == 0x0115);
  CHECK(m->bus.readME0(kErlAbs) == 0);

  // The external one: a line and its ENTER, then shifted symbols.
  CHECK(external("B=2*3\r"));
  CHECK(number(0x7908) == 0x0060);  // 6: exponent 0, mantissa 6
  CHECK(external("PRINT \"X\";"));
  CHECK(readDisplayBuffer(m->bus) == "PRINT \"X\";");
  CHECK(mock.kbdTap(0xB5, false));  // CL
  CHECK(external(""));

  // The card asleep between keystrokes (2026-10-13): its window reads as
  // whatever the bus holds, and the driver must take none of it as a key
  // or an ON -- the real keyboard types on as ever. Before the check bytes
  // (EXP_KBD_KEY_CHK), each key typed was cleared at once, as BREAK.
  for (int held : {0x00, 0xFF, 0x87, 0xEF, 0xF5}) {
    mock.setKbdWindowAsleep(held);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "H=5");
    for (int i = 0; i < 2'000'000; i++) stepOne(*m);
    CHECK(readDisplayBuffer(m->bus) == "H=5");
    tapKey(*m, pc1500::Key::Ent);
    CHECK(idle());
    CHECK(number(0x7938) == 0x0050);  // H = 5
    CHECK(m->bus.readME0(kErlAbs) == 0);
    m->bus.writeME0(0x7938, 0);
    m->bus.writeME0(0x793A, 0);
  }
  mock.setKbdWindowAsleep(-1);

  // ON = BREAK: a program waiting at INPUT stops, and the next line typed is
  // a command again, not INPUT's answer.
  std::string typeError;
  CHECK(pc1500::basic::typeBasicProgramText(m->bus, m->cpu, "10 INPUT E\n20 F=9\n", kCyclesPerFrame,
                                            kCyclesPerTimerTick, &typeError));
  tapKey(*m, pc1500::Key::Cl);
  tapKey(*m, pc1500::Key::Mode);  // PRO -> RUN
  CHECK(external("RUN\r"));       // waits at INPUT
  mock.kbdBreak();
  CHECK(idle());
  for (int i = 0; i < 3'000'000; i++) stepOne(*m);
  CHECK(idle());
  CHECK(external("G=1\r"));
  CHECK(number(0x7930) == 0x0010);  // G = 1
  CHECK(number(0x7928) == 0);       // F: line 20 never ran
  CHECK(number(0x7920) == 0);       // E: INPUT got nothing

  // OFF, then ON: still armed, and still typing.
  tapKey(*m, pc1500::Key::Off);
  for (int i = 0; i < 2'000'000; i++) stepOne(*m);
  CHECK(armed());
  m->cpu.pressOnKey();
  m->bus.ioPort().setOnKeyLine(true);
  m->cpu.requestMI();
  for (int i = 0; i < 200'000; i++) stepOne(*m);
  m->bus.ioPort().setOnKeyLine(false);
  CHECK(idle());
  CHECK(armed());
  CHECK(external("H=2\r"));
  CHECK(number(0x7938) == 0x0020);  // H = 2

  // A Bluetooth keyboard's boot reports, keys going down and up about as
  // fast as a typist's: Ctrl+J is ignored, Shift+= is +, F7 is CL, Enter
  // is held like the host keyboard's.
  auto hid = [&](uint8_t mods, uint8_t usage) {
    const uint8_t down[8] = {mods, 0, usage, 0, 0, 0, 0, 0}, up[8] = {mods, 0, 0, 0, 0, 0, 0, 0};
    mock.kbdReport(down);
    for (int i = 0; i < 50'000; i++) stepOne(*m);  // ~40ms
    mock.kbdReport(up);
    for (int i = 0; i < 50'000; i++) stepOne(*m);
  };
  hid(0x00, 0x0E);  // K
  hid(0x00, 0x40);  // F7: CL
  CHECK(external(""));
  CHECK(readDisplayBuffer(m->bus) == ">");  // the prompt CL leaves
  hid(0x01, 0x0D);  // Ctrl+J: nothing
  for (uint8_t u : {0x0D, 0x2E, 0x1E}) hid(0x00, u);  // J = 1
  hid(0x02, 0x2E);  // Shift+=: +
  hid(0x00, 0x1F);  // 2
  CHECK(external(""));
  CHECK(readDisplayBuffer(m->bus) == "J=1+2");
  hid(0x00, 0x28);  // Enter
  CHECK(external(""));
  CHECK(number(0x7948) == 0x0030);  // J = 3

  // AUTOSTAGE as well: the loop is in the image before it's staged, so the
  // SRAM copy has it, and the driver runs from there.
  mock.setConfigValue(pc1500::ExpansionMock::kConfigAutostage, 1);
  resetAndBoot();
  CHECK(mock.remapActive());
  CHECK(mock.romStagedVerified());
  CHECK(mock.sramByte(kbdLoop - 0x8800) == rom[0xE24A - 0xC000]);
  CHECK(armed());
  CHECK(external("I=3\r"));
  CHECK(number(0x7940) == 0x0030);  // I = 3

  // MCONF BLKBD=0 unhooks the driver at once (2026-10-05: on hardware the
  // driver went on reading a key byte nothing kept up any more, and every
  // character typed was wiped again). A key "held" there now must not matter.
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "MCONF BLKBD=0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(idle());
  CHECK(m->bus.readME0(0x79D4) == 0x00);
  mock.kbdHold(0xB5, true);  // CL, stuck
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "K=4");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(number(0x7950) == 0x0040);  // K = 4
  mock.kbdHold(0xB5, false);
#endif
}

// BLKBD (2026-10-04): pairing the external keyboard, against the mock's
// pretend keyboard (found, asks for 123456, connects). Needs MCONF BLKBD=1
// first; the result stays up until a key; BLKBD FORGET drops the bond.
void testBlkbdPairsKeyboard() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testBlkbdPairsKeyboard -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_blkbd");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  pc1500::ExpansionMock& mock = m->bus.expansionMock();
  auto run = [&](const std::string& line) {
    m->bus.writeME0(kErlAbs, 0);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m, 20'000'000));
    return m->bus.readME0(kErlAbs);
  };
  auto shown = [&]() {
    std::string text;
    for (int i = 0; i < 26; i++) text += static_cast<char>(m->bus.readME0(static_cast<uint16_t>(0x8000 + i)));
    return text.substr(0, text.find_last_not_of(' ') + 1);
  };

  run("NEW0");
  CHECK(run("BLKBD") == 0);
  CHECK(shown() == "BLKBD: MCONF BLKBD=1 FIRST");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  mock.setConfigValue(pc1500::ExpansionMock::kConfigBlkbd, 1);
  CHECK(run("BLKBD") == 0);  // searching, the code, then connected
  CHECK(shown() == "BLKBD OK: MOCK KEYBOARD");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 0);
  // The driver is on now (2026-10-06), though this boot had MCONF BLKBD=0:
  // the hook points at KBD_HOOK and BASWORD's flag is set. Until then only
  // the boot hook put it on, and the keyboard typed nothing until a power
  // cycle.
  CHECK(m->bus.readME0(0x785B) == 0x88 && m->bus.readME0(0x785C) == 0x0E);
  CHECK(m->bus.readME0(0x79D4) == 0x55);
  uint16_t loop = static_cast<uint16_t>(m->bus.readME0(0x8811) << 8 | m->bus.readME0(0x8812));  // KBD_LOOP
  CHECK(m->bus.readME0(loop) == m->bus.readME0(0xE24A));  // ROM1's loop is served there

  CHECK(run("BLKBD ?") == 0);  // what's arriving: nothing, from the pretend keyboard
  CHECK(shown() == "S0 R0 L0 00000000 PFF");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(run("BLKBD FORGET") == 0);
  CHECK(run("BLKBD X") == 1);
}

// An older PC-1500 ROM (2026-10-05, dumped from a real machine with SDSAVE M,
// so a 4-byte header first): its keyboard hook loads the vector at 79D5H
// into U and then jumps to whatever X held, so there's no driver for it.
// With MCONF BLKBD=1 the boot hook's copy is refused (E2B9H is D5H, not
// 38H), the hook stays unarmed and the machine's own keyboard works as
// before; BLKBD says why instead of pairing.
void testExternalKeyboardOldRom() {
#ifndef PC1500_HAVE_EXPANSION_KEYWORDS
  std::printf("SKIP: testExternalKeyboardOldRom -- built without the firmware sources.\n");
#else
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/S1500ROM.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.size() == 0x4004) rom.erase(rom.begin(), rom.begin() + 4);    // an old SDSAVE M's header
  if (rom.size() == 0x401B) rom.erase(rom.begin(), rom.begin() + 27);  // SDSAVE M's
  if (rom.size() != 0x4000 || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testExternalKeyboardOldRom -- S1500ROM.BIN, rom_8800.bin and/or rom.bin not found.\n");
    return;
  }
  CHECK(rom[0xE2B9 - 0xC000] == 0xD5);
  const uint16_t kbdLoop = static_cast<uint16_t>((expRom[0x11] << 8) | expRom[0x12]);

  fs::path sdDir = makeTempTestDir("expansion_keyword_test_kbd_old");
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  m->bus.setExtRam0000Size(0x4000);
  m->bus.setExtRamExtSize(0x2800);
  m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(),
                             0x800);
  m->bus.expansionMock().setRootDir(sdDir);
  pc1500::ExpansionMock& mock = m->bus.expansionMock();
  mock.setConfigValue(pc1500::ExpansionMock::kConfigBlkbd, 1);

  m->cpu.reset();
  for (long c = 0; !m->cpu.halted() && c < 20'000'000; c++) stepOne(*m);
  for (long i = 0; i < 4'000'000; i++) stepOne(*m);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));

  // Refused: nothing patched in, the hook not armed.
  CHECK(m->bus.readME0(kbdLoop) != rom[0xE24A - 0xC000]);
  CHECK(m->bus.readME0(0x79D4) == 0x00);

  // The machine's own keyboard, unaffected.
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "A=12+3");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(((m->bus.readME0(0x7900) << 8) | m->bus.readME0(0x7902)) == 0x0115);
  CHECK(m->bus.readME0(kErlAbs) == 0);

  // BLKBD says why.
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "BLKBD");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m, 20'000'000));
  std::string text;
  for (int i = 0; i < 26; i++) text += static_cast<char>(m->bus.readME0(static_cast<uint16_t>(0x8000 + i)));
  CHECK(text.substr(0, text.find_last_not_of(' ') + 1) == "BLKBD: NOT ON THIS ROM");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(waitForIdle(*m));
  CHECK(m->bus.readME0(kErlAbs) == 0);
#endif
}

// BLKEY$ (2026-10-06): INKEY$ for either keyboard. A program's INKEY$
// becomes BLKEY$ when it's loaded with MCONF BLKBD=1, and a save always
// writes INKEY$, so a file stays plain BASIC (RP2350/basic_xlate.h). The
// quoted "INKEY$" is text, and stays.
void testBlkeyLoadSaveTranslation() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomPath =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/"
      "Design01_NonDMA_8K_PV_Swap.cydsn/rom/rom_8800.bin";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomPath);
  if (rom.empty() || expRom.empty()) {
    std::printf("SKIP: testBlkeyLoadSaveTranslation -- ROM1.BIN and/or rom_8800.bin not found.\n");
    return;
  }
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_blkey_xlate");
  auto m = bootAndSettle(rom);
  loadExpansionRom(*m, expRom, sdDir);
  pc1500::ExpansionMock& mock = m->bus.expansionMock();
  auto run = [&](const std::string& line) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m, 20'000'000));
  };
  // Every 2-byte token hi,lo in the program's statements (line structure:
  // number hi, lo, length, body ending in CR; FF after the last).
  auto tokens = [](const std::vector<uint8_t>& p, uint8_t hi, uint8_t lo) {
    int n = 0;
    size_t i = 0;
    while (i + 3 <= p.size() && p[i] != 0xFF) {
      size_t len = p[i + 2], body = i + 3;
      bool quoted = false;
      for (size_t k = body; k + 1 < body + len && k + 1 < p.size(); k++) {
        if (p[k] == '"') {
          quoted = !quoted;
        } else if (!quoted && p[k] >= 0xE0) {
          if (p[k] == hi && p[k + 1] == lo) n++;
          k++;
        }
      }
      i = body + len;
    }
    return n;
  };

  run("NEW0");
  std::string error;
  CHECK(pc1500::basic::typeBasicProgramText(m->bus, m->cpu, "10 A$=INKEY$\n20 B$=\"INKEY$\"\n30 C$=BLKEY$\n",
                                            kCyclesPerFrame, kCyclesPerTimerTick, &error));
  std::vector<uint8_t> typed = pc1500::basic::readBasicProgramBytes(m->bus, &error);
  CHECK(tokens(typed, 0xF1, 0x5C) == 1 && tokens(typed, 0xE1, 0x53) == 1);

  run("SDSAVE \"K.BAS\"");  // BLKBD=0, and still INKEY$ for both
  std::vector<uint8_t> saved = ce158Program(readFile((sdDir / "K.BAS").string()));
  CHECK(tokens(saved, 0xF1, 0x5C) == 2 && tokens(saved, 0xE1, 0x53) == 0);

  run("NEW0");
  run("SDLOAD \"K.BAS\"");  // BLKBD=0: as saved
  CHECK(pc1500::basic::readBasicProgramBytes(m->bus, &error) == saved);

  mock.setConfigValue(pc1500::ExpansionMock::kConfigBlkbd, 1);
  run("NEW0");
  run("SDLOAD \"K.BAS\"");  // BLKBD=1: BLKEY$ for both
  std::vector<uint8_t> loaded = pc1500::basic::readBasicProgramBytes(m->bus, &error);
  CHECK(loaded.size() == saved.size());
  CHECK(tokens(loaded, 0xF1, 0x5C) == 0 && tokens(loaded, 0xE1, 0x53) == 2);
  std::string text(loaded.begin(), loaded.end());
  CHECK(text.find("\"INKEY$\"") != std::string::npos);

  run("SDSAVE \"K2.BAS\"");  // and back
  CHECK(ce158Program(readFile((sdDir / "K2.BAS").string())) == saved);
}

// BLKEY$ (2026-10-06) reads either keyboard: the external one's key (with the
// driver armed, MCONF BLKBD=1), and the PC-1500's own. The program first
// waits for no key, so RUN's own ENTER doesn't count.
void testBlkeyReadsEitherKeyboard() {
#ifndef PC1500_HAVE_EXPANSION_KEYWORDS
  std::printf("SKIP: testBlkeyReadsEitherKeyboard -- built without the firmware sources.\n");
#else
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  const std::string kExpRomDir =
      "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/Design01_NonDMA_8K_PV_Swap.cydsn/rom/";
  std::vector<uint8_t> rom = readFile(kRomPath);
  std::vector<uint8_t> expRom = readFile(kExpRomDir + "rom_8800.bin");
  std::vector<uint8_t> romBin = readFile(kExpRomDir + "rom.bin");
  if (rom.empty() || expRom.empty() || romBin.size() < 0x800) {
    std::printf("SKIP: testBlkeyReadsEitherKeyboard -- ROM1.BIN, rom_8800.bin and/or rom.bin not found.\n");
    return;
  }
  const uint16_t kbdLoop = static_cast<uint16_t>((expRom[0x11] << 8) | expRom[0x12]);
  const uint16_t kDriverIdle = static_cast<uint16_t>(kbdLoop + (0xE2AA - 0xE24A));
  fs::path sdDir = makeTempTestDir("expansion_keyword_test_blkey");
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  m->bus.setExtRam0000Size(0x4000);
  m->bus.setExtRamExtSize(0x2800);
  m->bus.loadExpansionModule(0, expRom.data(), expRom.size(), /*base=*/0x8800, /*requirePv=*/false,
                             /*usePuBank=*/false, /*dataWindowBase=*/0x8000,
                             /*dataWindowSize=*/0x800, /*instructionAddr=*/0x87FF, romBin.data(),
                             0x800);
  m->bus.expansionMock().setRootDir(sdDir);
  pc1500::ExpansionMock& mock = m->bus.expansionMock();
  mock.setConfigValue(pc1500::ExpansionMock::kConfigBlkbd, 1);
  auto idle = [&]() {
    for (long i = 0; i < 20'000'000; i++) {
      if (m->cpu.halted() && (m->cpu.p() == kIdleAddr || m->cpu.p() == kDriverIdle)) return true;
      stepOne(*m);
    }
    return false;
  };
  auto number = [&](uint16_t at) { return (m->bus.readME0(at) << 8) | m->bus.readME0(static_cast<uint16_t>(at + 2)); };

  m->cpu.reset();
  for (long c = 0; !m->cpu.halted() && c < 20'000'000; c++) stepOne(*m);
  for (long i = 0; i < 4'000'000; i++) stepOne(*m);
  tapKey(*m, pc1500::Key::Cl);
  typeText(*m, "NEW0");
  tapKey(*m, pc1500::Key::Ent);
  CHECK(idle());
  CHECK(m->bus.readME0(0x79D4) == 0x55);  // the driver is armed

  std::string error;
  CHECK(pc1500::basic::typeBasicProgramText(
      m->bus, m->cpu,
      "5 IF BLKEY$<>\"\" GOTO 5\n10 K$=BLKEY$:IF K$=\"\" GOTO 10\n20 B=0:IF K$=\"Q\" LET B=1\n"
      "30 IF K$=\"W\" LET B=2\n",
      kCyclesPerFrame, kCyclesPerTimerTick, &error));
  tapKey(*m, pc1500::Key::Cl);
  tapKey(*m, pc1500::Key::Mode);  // PRO -> RUN
  auto runAndPress = [&](auto press) {
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, "RUN");
    tapKey(*m, pc1500::Key::Ent);
    for (int i = 0; i < 400'000; i++) stepOne(*m);  // in the wait loop by now
    CHECK(!m->cpu.halted());
    press();
    CHECK(idle());
    CHECK(m->bus.readME0(kErlAbs) == 0);
  };

  // The external keyboard.
  runAndPress([&] { CHECK(mock.kbdChar('Q')); });
  CHECK(number(0x7908) == 0x0010);  // B = 1: K$ was "Q"

  // The PC-1500's own.
  runAndPress([&] { tapKey(*m, pc1500::Key::W); });
  CHECK(number(0x7908) == 0x0020);  // B = 2: K$ was "W"
#endif
}

// WFPING (2026-10-07, RP2350/net_ping.h): four rounds, then the summary;
// the host here is this machine, which always answers.
void testWifiPing() {
  auto f = bleFixture("testWifiPing");
  if (!f) return;
  CHECK(f->run("WFPING \"127.0.0.1\"") == 0);  // no Wi-Fi yet
  CHECK(f->shown() == "SSH: NO WI-FI - WFCON");
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 40);
  CHECK(f->run("WFPING") == 1);
  CHECK(f->run("WFPING \"\"") == 1);
  CHECK(f->run("WFCON \"HOST\"") == 0);
  f->key(pc1500::Key::Ent);
  CHECK(f->run("WFPING \"127.0.0.1\"", 40'000'000) == 0);
  std::printf("  %s\n", f->shown().c_str());
  CHECK(f->shown().rfind("4/4 REPLIES ", 0) == 0);
  for (long i = 0; i < 1'000'000; i++) stepOne(*f->m);
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 0);
}

// SSH (2026-10-07, RP2350/ssh_session.h): the arguments, the errors that
// need no host, SSHKEY's file and SSHFORGET. A session on a real host is
// testSshSessionLive's.
void testSshArgumentsAndErrors() {
  auto f = bleFixture("testSshArgumentsAndErrors");
  if (!f) return;
  CHECK(f->run("SSH \"paul@host\"") == 0);  // no Wi-Fi yet
  CHECK(f->shown() == "SSH: NO WI-FI - WFCON");
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 40);
  CHECK(f->run("SSH \"nouser\"") == 1);
  CHECK(f->run("SSH \"@host\"") == 1);
  CHECK(f->run("SSH \"paul@\"") == 1);
  CHECK(f->run("SSH \"paul@host:\"") == 1);
  CHECK(f->run("SSH \"paul@host:0\"") == 1);
  CHECK(f->run("SSH \"paul@host:99999\"") == 1);
  CHECK(f->run("SSH \"paul@host:2X\"") == 1);
  CHECK(f->run("SSH") == 1);

  CHECK(f->run("WFCON \"HOST\"") == 0);
  f->key(pc1500::Key::Ent);
  CHECK(f->run("SSH \"paul@127.0.0.1:1\"", 20'000'000) == 0);  // nothing listens there (Windows takes ~2s to say so)
  CHECK(f->shown() == "SSH: NO CONNECTION");
  // The mock holds the emulated clock while a command blocks, so the ~2s
  // connect took no emulated time: ROM1's key gate after the Enter that
  // started it is still shut. Let it open, as those seconds would.
  for (long i = 0; i < 1'000'000; i++) stepOne(*f->m);
  f->key(pc1500::Key::Ent);
  CHECK(f->m->bus.readME0(kErlAbs) == 40);

  CHECK(f->run("SSHKEY") == 0);
  CHECK(f->shown().rfind("SSHKEY.PUB ", 0) == 0);
  f->key(pc1500::Key::Ent);
  {
    std::ifstream in(f->sdDir / "SSHKEY.PUB");
    std::string line;
    std::getline(in, line);
    CHECK(line.rfind("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAI", 0) == 0);
    CHECK(line.size() > 12 && line.substr(line.size() - 19) == " pc1500@PC-1500 EMU");
  }
  CHECK(f->run("SSHKEY 1") == 1);
  CHECK(f->run("SSHFORGET \"host\"") == 40);  // not known
  CHECK(f->run("SSHFORGET") == 0);
  CHECK(f->shown() == "FORGET ALL HOSTS Y/N");
  f->key(pc1500::Key::Y);
}

// A session on a real host -- only with PC1500_SSH_TEST_HOST ("user@host")
// and PC1500_SSH_TEST_KEY (an unencrypted OpenSSH ed25519 key the host has
// in authorized_keys) set. Refusing the new host's key, then accepting it;
// a command typed on the PC-1500's keys, its output; BREAK as Ctrl-C;
// "exit" back to BASIC; the host known the next time.
static void tapTerminalText(BleFixture& f, const std::string& text) {
  for (char c : text) {
    pc1500::Key k = pc1500::Key::Space;
    if (c >= 'a' && c <= 'z') k = static_cast<pc1500::Key>(static_cast<int>(pc1500::Key::A) + (c - 'a'));
    else if (c == '\r') k = pc1500::Key::Ent;
    else if (c != ' ') continue;
    tapKey(*f.m, k);
  }
}

static bool stepUntil(BleFixture& f, const std::function<bool()>& done, long maxInstructions = 60'000'000) {
  for (long i = 0; i < maxInstructions; i++) {
    if (i % 1000 == 0 && done()) return true;
    stepOne(*f.m);
  }
  return done();
}

static bool shellPrinted(BleFixture& f, const std::string& text) {
  for (const auto& line : f.mock->ssh().lines())
    if (line.find(text) != std::string::npos) return true;
  return false;
}

void testSshSessionLive() {
  const char* target = std::getenv("PC1500_SSH_TEST_HOST");
  const char* keyFile = std::getenv("PC1500_SSH_TEST_KEY");
  if (!target || !keyFile) {
    std::printf("SKIP: testSshSessionLive -- PC1500_SSH_TEST_HOST/PC1500_SSH_TEST_KEY not set.\n");
    return;
  }
  auto f = bleFixture("testSshSessionLive");
  if (!f) return;
  CHECK(f->mock->ssh().loadDeviceKeyFile(keyFile));
  CHECK(f->run("WFCON \"HOST\"") == 0);
  f->key(pc1500::Key::Ent);
  std::string ssh = std::string("SSH \"") + target + "\"";
  std::string host = std::string(target).substr(std::string(target).find('@') + 1);

  CHECK(f->run(ssh) == 0);
  CHECK(f->shown().rfind("NEW HOST ", 0) == 0);
  CHECK(f->shown().size() == 26 && f->shown().substr(22) == " Y/N");
  std::printf("  %s\n", f->shown().c_str());
  f->key(pc1500::Key::N);  // refused: back to BASIC, not remembered
  CHECK(f->m->bus.readME0(kErlAbs) == 0);
  CHECK(!f->mock->ssh().knowsHost(host));

  CHECK(f->run(ssh) == 0);
  tapKey(*f->m, pc1500::Key::Y);
  CHECK(f->mock->ssh().knowsHost(host));
  CHECK(stepUntil(*f, [&] { return f->mock->ssh().terminal(); }));
  CHECK(stepUntil(*f, [&] {
    auto lines = f->mock->ssh().lines();
    return !lines.empty() && lines.back().find("$ ") != std::string::npos;
  }));
  tapTerminalText(*f, "echo pc fifteen hundred\r");
  CHECK(stepUntil(*f, [&] {
    for (const auto& line : f->mock->ssh().lines())
      if (line == "pc fifteen hundred") return true;
    return false;
  }));
  CHECK(f->shown().find('$') != std::string::npos);  // the prompt again, on the display

  tapTerminalText(*f, "sleep thirty\r");  // not a number: "sleep: invalid time interval"...
  CHECK(stepUntil(*f, [&] { return shellPrinted(*f, "sleep: invalid"); }));
  tapTerminalText(*f, "cat\r");  // BREAK (Ctrl-C) ends it
  for (long i = 0; i < 2'000'000; i++) stepOne(*f->m);
  f->m->cpu.pressOnKey();
  f->m->bus.ioPort().setOnKeyLine(true);
  f->m->cpu.requestMI();
  f->m->bus.ioPort().setOnKeyLine(false);
  CHECK(stepUntil(*f, [&] { return shellPrinted(*f, "^C"); }));

  tapTerminalText(*f, "exit\r");
  CHECK(waitForIdle(*f->m, 60'000'000));  // the session over: back at BASIC's prompt
  CHECK(f->m->bus.readME0(kErlAbs) == 0);
  for (const auto& line : f->mock->ssh().lines()) std::printf("  | %s\n", line.c_str());

  CHECK(f->run(ssh) == 0);  // known now: no question
  CHECK(f->shown().rfind("NEW HOST", 0) != 0);
  CHECK(stepUntil(*f, [&] { return f->mock->ssh().terminal(); }));
  tapTerminalText(*f, "exit\r");
  CHECK(waitForIdle(*f->m, 60'000'000));
}

// The clock (2026-10-08, RP2350/time_sync.h): WFCON sets it from SNTP in
// MCONF TZ's local time (an IANA name, any case, ' ' for '_'; DST
// included), BLCON from the host app's own local time -- never from
// another PC-1500 (the fake peer without a clock). MCONF TIMESYNC=0 leaves
// it alone; an unknown zone is ERROR 1. TIME is read back with BLPRINT,
// as mmddhh.mmss; the emulated uPD1990AC runs on the host's clock, so a
// second or two may pass before it's read.
void testClockSetOnConnect() {
  auto f = bleFixture("testClockSetOnConnect");
  if (!f) return;
  auto said = [&](const std::string& expr) {
    f->mock->clearBleText();
    CHECK(f->run("BLPRINT " + expr) == 0);
    std::string t = f->mock->bleText();
    return t.empty() ? t : t.substr(0, t.size() - 1);
  };
  // TIME as seconds from the start of the (31-day-month) year, to compare
  // allowing for the clock having ticked.
  auto clock = [&] {
    double t = std::stod(said("TIME"));
    long whole = static_cast<long>(t), frac = std::lround((t - static_cast<double>(whole)) * 10000);
    long month = whole / 10000, day = whole / 100 % 100, hour = whole % 100;
    return (((month * 31 + day) * 24 + hour) * 60 + frac / 100) * 60 + frac % 100;
  };
  auto at = [](long month, long day, long hour, long minute, long second) {
    return (((month * 31 + day) * 24 + hour) * 60 + minute) * 60 + second;
  };
  auto near = [](long got, long want) {
    bool ok = got >= want && got <= want + 3;
    if (!ok) std::printf("  clock %ld, expected %ld\n", got, want);
    return ok;
  };

  f->connect();  // MARVIN: another PC-1500 (no clock), only to read values with BLPRINT

  CHECK(f->run("MCONF TZ") == 0);
  CHECK(f->shown() == "TZ=UTC");
  f->key(pc1500::Key::Ent);
  CHECK(f->run("MCONF TZ=\"NOWHERE/X\"") == 1);
  CHECK(f->mock->timeZone() == "UTC");
  CHECK(f->run("MCONF TZ=\"ASIA/TOKYO\"") == 0);
  CHECK(f->mock->timeZone() == "Asia/Tokyo");
  CHECK(f->run("MCONF TIMESYNC") == 0);
  CHECK(f->shown() == "TIMESYNC=1");
  f->key(pc1500::Key::Ent);

  // 2026-07-04 23:59:30 UTC: 07-05 08:59:30 in Tokyo
  f->mock->setSntpUtcMs(1783209570000LL);
  CHECK(f->run("WFCON \"HOST\"") == 0);
  CHECK(f->shown() == "CONNECTED: 192.168.1.15");
  f->key(pc1500::Key::Ent);
  CHECK(near(clock(), at(7, 5, 8, 59, 30)));

  // Los Angeles, summer (PDT, UTC-7) then winter (PST, UTC-8)
  CHECK(f->run("MCONF TZ=\"AMERICA/LOS ANGELES\"") == 0);
  CHECK(f->mock->timeZone() == "America/Los_Angeles");
  CHECK(f->run("WFCON \"HOST\"") == 0);
  f->key(pc1500::Key::Ent);
  CHECK(near(clock(), at(7, 4, 16, 59, 30)));
  f->mock->setSntpUtcMs(1768075200000LL);  // 2026-01-10 20:00:00 UTC
  CHECK(f->run("WFCON \"HOST\"") == 0);
  f->key(pc1500::Key::Ent);
  CHECK(near(clock(), at(1, 10, 12, 0, 0)));

  // A POSIX rule works too, as typed.
  CHECK(f->run("MCONF TZ=\"EST5\"") == 0);
  CHECK(f->mock->timeZone() == "EST5");
  CHECK(f->run("WFCON \"HOST\"") == 0);
  f->key(pc1500::Key::Ent);
  CHECK(near(clock(), at(1, 10, 15, 0, 0)));

  // TIMESYNC=0: WFCON leaves the clock alone.
  CHECK(f->run("MCONF TIMESYNC=0") == 0);
  f->mock->setSntpUtcMs(1783209570000LL);
  CHECK(f->run("WFCON \"HOST\"") == 0);
  CHECK(f->shown() == "CONNECTED: 192.168.1.15");
  f->key(pc1500::Key::Ent);
  CHECK(near(clock(), at(1, 10, 15, 0, 0)));
  CHECK(f->run("MCONF TIMESYNC=1") == 0);

  // BLCON to another PC-1500 isn't asked the time...
  long kept = clock();
  f->connect();
  CHECK(near(clock(), kept));
  // ...the host app is: its local time, 2026-03-15 12:00:00.6 UTC at
  // UTC-5, rounded to 07:00:01.
  f->mock->setBlePeerClock(1773576000600LL, -5 * 3600);
  f->connect();
  CHECK(near(clock(), at(3, 15, 7, 0, 1)));
}

// Banked RAM (2026-11-09): the internal card's BANK 0-4. BANK switches with
// BASIC's program going along, each bank keeping its own; BANKSUB calls a
// line or label in another bank's program and BANKRTN comes back to the
// statement after it, with the variables (above 4000H) shared and the
// callee's own FOR/GOSUB left behind. BANK alone shows the bank. A bank's
// lost or wrong pointers are found again from its lines; a bank with no
// program becomes an empty one. Plain BANK n inside a program in a bank is
// ERROR 1 (BANKSUB is the way); the dongle has no banks (ERROR 40).
// Machine code switches with the ROM's BANK_RAW (8819H), which leaves
// BASIC's pointers alone.
void testBankKeywords() {
  auto f = bleFixture("testBankKeywords", 0, 0x2800, false, true);
  if (!f) return;
  pc1500::Bus& bus = f->m->bus;
  // A, at 7900H, as exponent << 8 | the first two digits
  auto a = [&]() { return (bus.readME0(0x7900) << 8) | bus.readME0(0x7902); };
  auto ptrs = [&]() {
    return std::array<uint16_t, 2>{static_cast<uint16_t>(bus.readME0(0x7865) << 8 | bus.readME0(0x7866)),
                                   static_cast<uint16_t>(bus.readME0(0x7867) << 8 | bus.readME0(0x7868))};
  };
  // `line` (RUN, GOTO n) in RUN mode, then back to PRO for more lines;
  // its error number.
  auto runProgram = [&](const char* line = "RUN") {
    bus.writeME0(kErlAbs, 0);
    tapKey(*f->m, pc1500::Key::Cl);
    tapKey(*f->m, pc1500::Key::Mode);  // PRO -> RUN: RUN in PRO mode is ERROR 26
    tapKey(*f->m, pc1500::Key::Cl);
    typeText(*f->m, line);
    tapKey(*f->m, pc1500::Key::Ent);
    CHECK(waitForIdle(*f->m, 20'000'000));
    int erl = bus.readME0(kErlAbs);
    tapKey(*f->m, pc1500::Key::Cl);
    tapKey(*f->m, pc1500::Key::Mode);  // back to PRO
    CHECK(waitForIdle(*f->m));
    return erl;
  };

  CHECK(f->run("BANK") == 0);
  CHECK(f->shown() == "BANK 0");
  f->key(pc1500::Key::Ent);

  // BANK 0's program calls into BANK 1 by line and BANK 2 by label.
  CHECK(f->typeProgram("10 A=1\n20 BANKSUB 1,100\n30 A=A+10\n40 BANKSUB 2,\"SUB\"\n50 A=A+1000\n60 END\n"));
  auto bank0 = ptrs();
  CHECK(bank0[0] == 0x00C5);
  CHECK(f->run("BANK 1") == 0);
  CHECK(bus.internalCardBank() == 1);
  CHECK(ptrs()[0] == 0x00C5 && ptrs()[1] == 0x00C5);  // never used: an empty program
  CHECK(bus.readME0(0x00C5) == 0xFF);
  // The callee: its own FOR and GOSUB, left open as BANKRTN leaves.
  CHECK(f->typeProgram("100 FOR I=1 TO 3\n110 GOSUB 200\n120 BANKRTN\n200 A=A*2\n210 RETURN\n"));
  auto bank1 = ptrs();
  CHECK(f->run("BANK 2") == 0);
  CHECK(f->typeProgram("300 \"SUB\" A=A+100:BANKRTN\n"));
  CHECK(f->run("BANK 0") == 0);
  CHECK(ptrs() == bank0);
  CHECK(runProgram() == 0);
  CHECK(bus.internalCardBank() == 0);  // back where it started
  CHECK(a() == 0x0311);                // ((1*2)+10+100)+1000 = 1112
  CHECK(ptrs() == bank0);
  CHECK(f->mock->bankSelects() >= 6);

  // Each bank still lists its own program.
  CHECK(f->run("BANK 1") == 0);
  CHECK(ptrs() == bank1);
  CHECK(bus.readME0(0x00C6) == 100);  // line 100 first

  // BANK n inside a program in a bank: ERROR 1, the program stays put.
  f->run("130 BANK 2");  // typed in PRO mode: a line added (typeProgram would NEW first)
  CHECK(runProgram("GOTO 130") == 1);
  CHECK(bus.internalCardBank() == 1);
  bank1 = ptrs();

  // BANKSUB at the prompt, or BANKRTN with nothing to return to.
  CHECK(f->run("BANKSUB 2,300") == 1);
  CHECK(f->run("BANKRTN") == 40);

  // Lost pointers: found again from the lines.
  CHECK(f->run("BANK 0") == 0);
  auto saved = f->mock->bankPtrs();
  saved[1] = {0x12, 0x34, 0x00, 0x10};  // nonsense
  f->mock->setBankPtrs(saved);
  CHECK(f->run("BANK 1") == 0);
  CHECK(ptrs() == bank1);

  // A bank holding no program (data, say): an empty one.
  CHECK(f->run("BANK 0") == 0);
  f->mock->setCardV(static_cast<uint8_t>(pc1500::ExpansionMock::cardVForBank(3)));
  bus.writeME0(0x00C5, 0x12);
  bus.writeME0(0x00C6, 0x34);
  f->mock->setCardV(0);
  CHECK(f->run("BANK 3") == 0);
  CHECK(ptrs()[0] == 0x00C5 && ptrs()[1] == 0x00C5);
  CHECK(bus.readME0(0x00C5) == 0xFF);
  CHECK(f->run("BANK 0") == 0);
  CHECK(ptrs() == bank0);

  // Out of range.
  CHECK(f->run("BANK 5") == 1);

  // Machine code: BANK_RAW (8819H) with A = 2, from fixed RAM at 4100H:
  // LDI A,2 / SJP 8819H / RTN. BASIC's pointers stay; bank 2 is in.
  int before = f->mock->bankSelects();
  const uint8_t code[] = {0xB5, 0x02, 0xBE, 0x88, 0x19, 0x9A};
  for (size_t i = 0; i < sizeof code; i++) bus.writeME0(static_cast<uint16_t>(0x4100 + i), code[i]);
  CHECK(f->run("CALL &4100") == 0);
  CHECK(bus.internalCardBank() == 2);
  CHECK(f->mock->bankSelects() == before + 1);
  CHECK(ptrs() == bank0);
  // A = FFH asks which bank is in: LDI A,FFH / SJP 8819H / STA (4110H) / RTN.
  const uint8_t ask[] = {0xB5, 0xFF, 0xBE, 0x88, 0x19, 0xAE, 0x41, 0x10, 0x9A};
  for (size_t i = 0; i < sizeof ask; i++) bus.writeME0(static_cast<uint16_t>(0x4120 + i), ask[i]);
  bus.writeME0(0x4110, 0x00);
  CHECK(f->run("CALL &4120") == 0);
  CHECK(bus.readME0(0x4110) == 2);
  CHECK(bus.internalCardBank() == 2);
  CHECK(f->mock->bankSelects() == before + 1);  // nothing switched
  bus.writeME0(0x4101, 0x00);  // and back, A = 0
  CHECK(f->run("CALL &4100") == 0);
  CHECK(bus.internalCardBank() == 0);
  CHECK(runProgram() == 0);  // the program still runs
  CHECK(a() == 0x0311);
}

// The dongle has no banks: BANK and BANKSUB are ERROR 40.
void testBankOnDongle() {
  auto f = bleFixture("testBankOnDongle");
  if (!f) return;
  CHECK(f->run("BANK") == 40);
  CHECK(f->run("BANK 1") == 40);
}

// The internal card (2026-11-09): BASIC boots onto the card's BANK 0 as
// it does onto a plain 16K at 0000H -- the same RAM scan, programs from
// 00C5H -- and a program typed there is in the card's SRAM block 0, not
// in any other bank.
void testInternalCardBasicBootsOnBank0() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  std::vector<uint8_t> rom = readFile(kRomPath);
  if (rom.empty()) {
    std::printf("SKIP: testInternalCardBasicBootsOnBank0 -- ROM1.BIN not found.\n");
    return;
  }
  auto plain = bootAndSettle(rom);
  auto boot = [&](BootedMachine& m) {
    m.bus.ioPort().useManualRtcClock();
    m.bus.loadME0(0xC000, rom.data(), rom.size());
    m.bus.setExtRamExtSize(0x2800);
    m.bus.setInternalCard(true);
    m.cpu.reset();
    for (long i = 0; i < 20'000'000 && !m.cpu.halted(); i++) stepOne(m);
    for (long i = 0; i < 4'000'000; i++) stepOne(m);
  };
  auto card = std::make_unique<BootedMachine>();
  boot(*card);
  for (uint16_t a = 0x7863; a <= 0x7868; a++) CHECK(card->bus.readME0(a) == plain->bus.readME0(a));
  CHECK(waitForIdle(*card));
  tapKey(*card, pc1500::Key::Cl);  // the cold boot's NEW0 check
  typeText(*card, "NEW0");
  tapKey(*card, pc1500::Key::Ent);
  CHECK(waitForIdle(*card));
  CHECK(card->bus.readME0(0x7865) == 0x00);  // program start 00C5H
  CHECK(card->bus.readME0(0x7866) == 0xC5);
  std::string loadError;
  CHECK(pc1500::basic::typeBasicProgramText(card->bus, card->cpu, "10 A=1\n", kCyclesPerFrame,
                                            kCyclesPerTimerTick, &loadError));
  const std::vector<uint8_t>& sram = card->bus.expansionMock().cardSram();
  CHECK(sram[0x00C5] == 0x00);  // line 10, big-endian
  CHECK(sram[0x00C6] == 0x0A);
  CHECK(sram[4 * 0x4000 + 0x00C5] == 0xFF);  // BANK 1 untouched
}

// CE-1638 (2026-11-09), as its manual (Flash_and_RAM_Drive_Manual_V1.4,
// Annex A) sets one up: NEW0, BANKSW.BAS RUN puts the formatter at 4100H,
// CALL&4100 formats all eight banks (PEEK&D4 = 7 after), then the vendor
// switcher CALL&D5,X moves between banks with each bank's program kept.
// No expansion module: CE-163x users have none.
// X= and the CALL are typed as two lines, as the manual shows them: on one
// line ("X=2:CALL &D5,X") the switcher's return gives ERROR 1 -- not
// checked on a real CE-1638.
void testCe1638VendorFormatAndSwitch() {
  const std::string kRomPath = "C:/Users/paulc/Documents/PC1500/ROM1.BIN";
  std::vector<uint8_t> rom = readFile(kRomPath);
  if (rom.empty()) {
    std::printf("SKIP: testCe1638VendorFormatAndSwitch -- ROM1.BIN not found.\n");
    return;
  }
  auto m = std::make_unique<BootedMachine>();
  m->bus.ioPort().useManualRtcClock();
  m->bus.loadME0(0xC000, rom.data(), rom.size());
  m->bus.setBankedModule(pc1500::Bus::BankedModule::Ce1638);
  m->cpu.reset();
  for (long i = 0; i < 20'000'000 && !m->cpu.halted(); i++) stepOne(*m);
  for (long i = 0; i < 4'000'000; i++) stepOne(*m);
  pc1500::Bus& bus = m->bus;
  auto command = [&](const std::string& line) {
    bus.writeME0(kErlAbs, 0);
    tapKey(*m, pc1500::Key::Cl);
    typeText(*m, line);
    tapKey(*m, pc1500::Key::Ent);
    CHECK(waitForIdle(*m, 20'000'000));
    if (bus.readME0(kErlAbs) != 0) std::printf("  %s: ERROR %d\n", line.c_str(), bus.readME0(kErlAbs));
    return bus.readME0(kErlAbs);
  };
  auto ptr = [&](uint16_t at) { return static_cast<uint16_t>(bus.readME0(at) << 8 | bus.readME0(at + 1)); };
  CHECK(waitForIdle(*m));
  CHECK(command("NEW0") == 0);  // the cold boot's NEW0 check
  CHECK(ptr(0x7865) == 0x00C5);

  std::string error;
  CHECK(pc1500::basic::typeBasicProgramText(
      bus, m->cpu,
      "10 POKE &4100,&B5,&00,&BE,&41,&0F,&DD,&B7,&08,&99,&08\n"
      "20 POKE &410A,&BE,&00,&D6,&9A,&04,&2A,&FD,&C8,&68,&58\n"
      "30 POKE &4114,&2E,&68,&68,&2E,&B5,&00,&1A,&18,&6A,&C4\n"
      "40 POKE &411E,&51,&88,&03,&4A,&30,&48,&41,&6A,&3F,&F5\n"
      "50 POKE &4128,&88,&03,&FD,&8A,&AE,&00,&D4,&9A,&FF,&BE\n"
      "60 POKE &4132,&E2,&4A,&B7,&0F,&89,&30,&BE,&00,&D3,&BA\n"
      "70 POKE &413C,&E3,&3F,&4A,&00,&04,&5A,&FE,&58,&00,&4A\n"
      "80 POKE &4146,&65,&48,&78,&FD,&88,&FD,&98,&B7,&08,&8B\n"
      "90 POKE &4150,&0A,&BE,&00,&F8,&2A,&68,&58,&2E,&68,&68\n"
      "100 POKE &415A,&2E,&FD,&0A,&FD,&1A,&E9,&78,&63,&00,&6A\n"
      "110 POKE &4164,&05,&F5,&88,&03,&9A,&01,&04,&01,&04,&01\n"
      "120 POKE &416E,&04,&FF\n",
      kCyclesPerFrame, kCyclesPerTimerTick, &error));
  if (!error.empty()) std::printf("  typeBasicProgramText: %s\n", error.c_str());
  tapKey(*m, pc1500::Key::Mode);  // PRO -> RUN
  CHECK(command("RUN") == 0);
  CHECK(bus.readME0(0x4100) == 0xB5);
  CHECK(bus.readME0(0x416F) == 0xFF);
  CHECK(command("CALL &4100") == 0);
  CHECK(bus.readME0(0x00D4) == 7);  // PEEK&D4: the last bank formatted
  CHECK(bus.bankedModuleBank() == 7);
  // Every bank carries the switcher at 00C5H.
  for (int bank = 0; bank < 8; ++bank)
    CHECK(bus.bankedRam()[static_cast<size_t>(bank) * 0x4000 + 0x00D5] ==
          bus.bankedRam()[7 * 0x4000 + 0x00D5]);

  // Bank 7: NEW&104, a program. Bank 2: another. Back: each still there.
  // NEW and program lines in PRO mode, CALL and RUN in RUN mode.
  tapKey(*m, pc1500::Key::Mode);  // RUN -> PRO
  CHECK(command("NEW 260") == 0);
  uint16_t start = ptr(0x7865);
  CHECK(start >= 0x0104 && start <= 0x0106);
  CHECK(command("10 A=7") == 0);
  CHECK(bus.readME0(start + 1) == 10);
  tapKey(*m, pc1500::Key::Mode);  // PRO -> RUN
  CHECK((command("X=2") | command("CALL &D5,X")) == 0);
  CHECK(bus.bankedModuleBank() == 2);
  CHECK(bus.readME0(0x00D4) == 2);
  tapKey(*m, pc1500::Key::Mode);
  CHECK(command("NEW 260") == 0);
  CHECK(command("20 A=2") == 0);
  tapKey(*m, pc1500::Key::Mode);
  CHECK(bus.readME0(ptr(0x7865) + 1) == 20);
  CHECK((command("X=7") | command("CALL &D5,X")) == 0);
  CHECK(bus.bankedModuleBank() == 7);
  CHECK(ptr(0x7865) == start);
  CHECK(bus.readME0(start + 1) == 10);
  CHECK(command("RUN") == 0);
  CHECK(bus.readME0(0x7900) == 0x00);  // A = 7: exponent 0
  CHECK(bus.readME0(0x7902) == 0x70);
  CHECK((command("X=2") | command("CALL &D5,X")) == 0);
  CHECK(bus.readME0(ptr(0x7865) + 1) == 20);
}

// SDLOAD M of a banked program's file (2026-11-09, build-lh5801.sh
// --banks=card): FFH 'B', the CALL address, a count, then per segment
// bank (FFH: none), address, length; the bytes follow. Each bank's piece
// goes in raw, the bank that was in is put back, then the CALL. Here
// BANK 3 gets FF AA BB at 00C5H and fixed code at 4120H asks BANK_RAW
// which bank is in (LDI A,FFH / SJP 8819H / STA (4110H) / RTN). On the
// dongle, which has no banks, the file is ERROR 40.
static void writeSegmentFile(const fs::path& path) {
  const uint8_t code[] = {0xB5, 0xFF, 0xBE, 0x88, 0x19, 0xAE, 0x41, 0x10, 0x9A};
  std::vector<uint8_t> f = {0xFF, 'B', 0x41, 0x20, 2,
                            3, 0x00, 0xC5, 0x00, 3,
                            0xFF, 0x41, 0x20, 0x00, static_cast<uint8_t>(sizeof code),
                            0xFF, 0xAA, 0xBB};
  f.insert(f.end(), code, code + sizeof code);
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(f.data()), static_cast<std::streamsize>(f.size()));
}

void testSdloadBankedSegments() {
  auto f = bleFixture("testSdloadBankedSegments", 0, 0x2800, false, true);
  if (!f) return;
  pc1500::Bus& bus = f->m->bus;
  writeSegmentFile(f->sdDir / "SEGS.BIN");
  bus.writeME0(0x4110, 0x77);
  CHECK(f->run("SDLOAD M \"SEGS.BIN\"") == 0);
  CHECK(bus.readME0(0x4110) == 0);       // the CALL ran, with BANK 0 back in
  CHECK(bus.internalCardBank() == 0);
  CHECK(bus.readME0(0x4120) == 0xB5);
  f->mock->setCardV(static_cast<uint8_t>(pc1500::ExpansionMock::cardVForBank(3)));
  CHECK(bus.readME0(0x00C5) == 0xFF);
  CHECK(bus.readME0(0x00C6) == 0xAA);
  CHECK(bus.readME0(0x00C7) == 0xBB);
  f->mock->setCardV(0);

  auto d = bleFixture("testSdloadBankedSegments (dongle)");
  if (!d) return;
  writeSegmentFile(d->sdDir / "SEGS.BIN");
  CHECK(d->run("SDLOAD M \"SEGS.BIN\"") == 40);
}

// The value of C (7910H), a BASIC number: binary (B2H at +4) or decimal
// (exponent, sign, ten BCD digits).
static double numberAtC(BleFixture& f) {
  uint8_t r[8];
  for (int i = 0; i < 8; i++) r[i] = f.m->bus.readME0(static_cast<uint16_t>(0x7910 + i));
  if (r[4] == 0xB2) return static_cast<int16_t>((r[5] << 8) | r[6]);
  double v = 0;
  int exponent = static_cast<int8_t>(r[0]);
  for (int i = 0; i < 10; i++) {
    int d = (i & 1) ? (r[2 + i / 2] & 0x0F) : (r[2 + i / 2] >> 4);
    v += d * std::pow(10.0, exponent - i);
  }
  return (r[1] & 0x80) ? -v : v;
}

// The GP* keywords (2026-12-09, RP2350/gpio_user.h) on the dongle: GP28 is
// its one spare pin, taken while MCONF BRIDGEINT (the default) or BLDISP
// is on. GPOUT, GPIN, GPPULL, GPADC, GPPWM, GPLS through the firmware's
// gpio_user.c, as the mock's simulated pin sees them; ERROR 19 for a pin
// not on the list or taken, or a value out of range; ERROR 1 for a string.
void testGpioKeywords() {
  auto f = bleFixture("testGpioKeywords");
  if (!f) return;
  auto pin = [&]() { return f->mock->gpioPin(28); };
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 TAKEN: BRIDGEINT");
  CHECK(f->run("GPOUT 28,1") == 19);  // taken
  CHECK(!pin().output);
  CHECK(f->run("MCONF BRIDGEINT=0") == 0);

  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 -- (ADC2)");
  CHECK(f->run("GPOUT 28,1") == 0);
  CHECK(pin().output && pin().level);
  CHECK(f->run("GPOUT 28,0") == 0);
  CHECK(pin().output && !pin().level);
  CHECK(f->run("A=7") == 0);
  CHECK(f->run("GPOUT 20+8,A") == 0);  // expressions; not 0: 1
  CHECK(pin().output && pin().level);
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 OUT 1");
  CHECK(f->run("GPOUT 27,1") == 19);  // not on this board's list
  CHECK(f->run("GPOUT 300,1") == 19);
  CHECK(f->run("GPOUT 28,\"A\"") == 1);
  CHECK(f->run("GPOUT 28") == 1);
  CHECK(f->run("GPOUT") == 1);

  // GPIN: an input now, its level
  f->mock->setGpioInput(28, true);
  CHECK(f->run("C=GPIN(28)") == 0);
  CHECK(numberAtC(*f) == 1);
  CHECK(!pin().output);
  f->mock->setGpioInput(28, false);
  CHECK(f->run("P=28") == 0);
  CHECK(f->run("C=GPIN(P)+5") == 0);
  CHECK(numberAtC(*f) == 5);
  CHECK(f->run("C=GPIN(27)") == 19);
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 IN 0");

  // GPPULL
  CHECK(f->run("GPPULL 28,1") == 0);
  CHECK(pin().pull == 1);
  CHECK(f->run("GPPULL 28,2") == 0);
  CHECK(pin().pull == 2);
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 IN 0 DOWN");
  CHECK(f->run("GPPULL 28,3") == 19);
  CHECK(f->run("GPPULL 28,0") == 0);
  CHECK(pin().pull == 0);

  // GPADC: 0-4095; the pin's pull off
  f->mock->setGpioAdc(28, 2048);
  CHECK(f->run("GPPULL 28,1") == 0);
  CHECK(f->run("C=GPADC(28)") == 0);
  CHECK(numberAtC(*f) == 2048);
  CHECK(pin().adc && pin().pull == 0);
  f->mock->setGpioAdc(28, 4095);
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 ADC 4095");

  // GPPWM: duty with two decimals, the frequency 1000 by default
  CHECK(f->run("GPPWM 28,12.5") == 0);
  CHECK(pin().pwm && pin().pwmDuty == 1250 && pin().pwmFreq == 1000);
  CHECK(f->run("GPPWM 28,33.333,20000") == 0);
  CHECK(pin().pwm && pin().pwmDuty == 3333 && pin().pwmFreq == 20000);
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 PWM 33.33% 20000HZ");
  CHECK(f->run("GPPWM 28,100,100000") == 0);
  CHECK(pin().pwmDuty == 10000 && pin().pwmFreq == 100000);
  CHECK(f->run("GPPWM 28,101") == 19);
  CHECK(f->run("GPPWM 28,-1") == 19);
  CHECK(f->run("GPPWM 28,50,9") == 19);
  CHECK(f->run("GPPWM 28,50,100001") == 19);
  CHECK(f->run("GPPWM 28,\"X\"") == 1);
  CHECK(pin().pwm && pin().pwmDuty == 10000);  // none of those changed it
  CHECK(f->run("GPPWM 28,0") == 0);  // off: an input
  CHECK(!pin().pwm && !pin().output);
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 IN 0");

  // In a program
  CHECK(f->typeProgram("10 GPOUT 28,1\n20 C=GPIN(28)\n30 END\n"));
  f->key(pc1500::Key::Mode);  // PRO -> RUN mode
  CHECK(f->run("RUN") == 0);
  CHECK(!pin().output);  // GPIN made it an input again
  CHECK(numberAtC(*f) == 0);

  // MCONF BLDISP=1 takes it back: no longer driven, pulled down for the
  // screen trigger
  CHECK(f->run("GPOUT 28,1") == 0);
  CHECK(f->run("MCONF BLDISP=1") == 0);
  CHECK(!pin().output && pin().pull == 2);
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP28 TAKEN: BLDISP");
  CHECK(f->run("C=GPADC(28)") == 19);
  CHECK(f->run("MCONF BLDISP=0") == 0);
}

// The card's five pins: GPIO26 has no ADC; GPIO44/45 share PWM slice 10
// (channels A and B), so one frequency; 46/47 slice 11.
void testGpioKeywordsCard() {
  auto f = bleFixture("testGpioKeywordsCard", 0x4000, 0x2800, false, true);
  if (!f) return;
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002) == "GP26 --");
  CHECK(f->shown(0x8002 + 30) == "GP44 -- (ADC4)");
  CHECK(f->run("C=GPADC(26)") == 19);
  f->mock->setGpioAdc(47, 100);
  CHECK(f->run("C=GPADC(47)") == 0);
  CHECK(numberAtC(*f) == 100);
  CHECK(f->run("GPOUT 28,1") == 19);  // the dongle's pin, not the card's
  CHECK(f->run("GPOUT 26,1") == 0);
  CHECK(f->mock->gpioPin(26).output);

  CHECK(f->run("GPPWM 44,50") == 0);
  CHECK(f->run("GPPWM 45,25,2000") == 19);  // slice 10 runs at 1000 Hz
  CHECK(!f->mock->gpioPin(45).pwm);
  CHECK(f->run("GPPWM 45,25,1000") == 0);
  CHECK(f->mock->gpioPin(45).pwm && f->mock->gpioPin(45).pwmDuty == 2500);
  CHECK(f->run("GPPWM 44,50,2000") == 19);  // 45 still at 1000
  CHECK(f->run("GPPWM 45,0") == 0);
  CHECK(f->run("GPPWM 44,50,2000") == 0);  // alone on the slice now
  CHECK(f->mock->gpioPin(44).pwmFreq == 2000);
  CHECK(f->run("GPPWM 46,10,500") == 0);  // slice 11: its own frequency
  CHECK(f->run("GPLS") == 0);
  CHECK(f->shown(0x8002 + 30) == "GP44 PWM 50% 2000HZ");
  CHECK(f->shown(0x8002 + 90) == "GP46 PWM 10% 500HZ");
  CHECK(f->run("GPPWM 44,0") == 0);
  CHECK(f->run("GPPWM 46,0") == 0);
}

// Sleep (2026-12-09): a driven or pulled pin keeps the MCU to DORMANT, even
// with POWMANDELAY 0 (straight to POWMAN otherwise); a PWM keeps it awake.
void testGpioSleep() {
  auto f = bleFixture("testGpioSleep", 0x4000, 0x2800, true);
  if (!f) return;
  CHECK(f->run("MCONF BRIDGEINT=0") == 0);
  sleepOn(*f, 0);
  idleMs(*f, 200);
  CHECK(f->mock->asleepNow());
  int powman = f->mock->powmanCount();
  CHECK(powman >= 1);

  CHECK(f->run("GPOUT 28,1") == 0);
  idleMs(*f, 200);
  CHECK(f->mock->asleepNow());
  CHECK(f->mock->powmanCount() == powman);  // DORMANT
  CHECK(f->mock->gpioPin(28).output && f->mock->gpioPin(28).level);  // kept

  CHECK(f->run("GPPWM 28,50") == 0);
  idleMs(*f, 200);
  CHECK(!f->mock->asleepNow());  // the PWM runs: awake
  CHECK(f->mock->gpioPin(28).pwm);

  CHECK(f->run("GPPWM 28,0") == 0);  // an input, no pull: nothing to keep
  idleMs(*f, 200);
  CHECK(f->mock->asleepNow());
  CHECK(f->mock->powmanCount() > powman);

  CHECK(f->run("GPPULL 28,1") == 0);  // a pull: DORMANT again
  powman = f->mock->powmanCount();
  idleMs(*f, 200);
  CHECK(f->mock->asleepNow());
  CHECK(f->mock->powmanCount() == powman);
  CHECK(f->run("GPPULL 28,0") == 0);
}

int main(int argc, char** argv) {
  // expansion_keyword_test [part of a test's name]: only the tests whose
  // names contain it (the whole suite takes about 11 minutes).
  const char* only = argc > 1 ? argv[1] : nullptr;
  std::setvbuf(stdout, nullptr, _IONBF, 0);  // a crash keeps every line printed before it
#if defined(_MSC_VER) && defined(_DEBUG)
  // A Debug CRT/STL assertion goes to stderr instead of a popup dialog, so
  // an unattended run reports it instead of waiting for a click.
  _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
  _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
  // TESTTRACE=1: each test's name as it starts; an uncaught exception's
  // message before the abort (2026-11-01: a full run aborted, no test alone did).
  static const bool trace = std::getenv("TESTTRACE") != nullptr;
  std::set_terminate([] {
    if (auto e = std::current_exception()) {
      try {
        std::rethrow_exception(e);
      } catch (const std::exception& x) {
        std::printf("TERMINATE: %s\n", x.what());
      } catch (...) {
        std::printf("TERMINATE: a non-std exception\n");
      }
    } else {
      std::printf("TERMINATE: no exception (a joinable std::thread destroyed?)\n");
    }
    std::abort();
  });
  // TESTFROM=<test> / TESTTO=<test>: only the tests from one to the other,
  // in the suite's order (for bisecting an order-dependent failure).
  const char* from = std::getenv("TESTFROM");
  const char* to = std::getenv("TESTTO");
  bool inRange = from == nullptr, pastRange = false;
#define RUN(test)                                                                \
  do {                                                                           \
    if (from && std::string(#test) == from) inRange = true;                     \
    if (inRange && !pastRange &&                                                 \
        (!only || std::string(#test).find(only) != std::string::npos)) {        \
      if (trace) std::printf("=== %s\n", #test);                                 \
      test();                                                                    \
    }                                                                            \
    if (to && std::string(#test) == to) pastRange = true;                       \
  } while (0)
  RUN(testCe150Plotter);
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  RUN(testBasicXlateChunks);
  RUN(testKbdLayouts);
#endif
  RUN(testCe150CodesSaveLoadAndHandOver);
  if (only) RUN(testCe150Globe);  // only when asked for: it takes minutes
  RUN(testFnKeysAndStateSaveRestore);
  RUN(testKeywordsInProgramWithExpressions);
  RUN(testExternalKeyboardDriver);
  RUN(testCommandHistory);
  RUN(testHelp);
  RUN(testGpioKeywords);
  RUN(testGpioKeywordsCard);
  RUN(testGpioSleep);
  RUN(testEcupdate);
  RUN(testStsaveAllBanks);
  RUN(testHistoryStageSleep);
  RUN(testPowerOnSleepConfigs);
  RUN(testBlkbdPairsKeyboard);
  RUN(testExternalKeyboardOldRom);
  RUN(testBlkeyLoadSaveTranslation);
  RUN(testBlkeyReadsEitherKeyboard);

  RUN(testMconfShowsAndSetsSettings);
  RUN(testBleScanConnectAndDisconnect);
  RUN(testBleAdvertiseWaitsForPeer);
  RUN(testBlePairing);
  RUN(testWifiScanConnectAndPassword);
  RUN(testWifiConnectByNameAndForget);
  RUN(testWifiStatAndMlogClear);
  RUN(testWifiPing);
  RUN(testClockSetOnConnect);
  RUN(testSshArgumentsAndErrors);
  RUN(testSshSessionLive);
  RUN(testBlePutToPeer);
  RUN(testBleGetFromPeer);
  RUN(testBleGetFromHost);
  RUN(testBleMessaging);
  RUN(testSdeofEndsReadLoop);
  RUN(testSdopenModes);
  RUN(testSdreadSdwriteRawBytes);
  RUN(testSdReadBytesFromMachineCode);
  RUN(testZipZiptest);
  RUN(testZipZork1);
  RUN(testZipBreak);
  RUN(testSleepKeywordsWake);
  RUN(testZipZiptestDormant);
  RUN(testZipZiptestPowman);
  RUN(testZipZork1Powman);
  RUN(testZipConsoleKeys);
  RUN(testZipSaveRestore);
  RUN(testZipGamePrompt);
  RUN(testZipResume);
  RUN(testZipMirror);
  RUN(testZipMirrorRestore);
  RUN(testScreenBasic);
  RUN(testFlStore);
  RUN(testRestartInKeyWait);
  RUN(testRestartInBrowseAsleep);
  RUN(testZipPowerCycle);
  RUN(testFlZwrap);
  RUN(testZipTypingSpeed);
  RUN(testZipKeyCodes);
  RUN(testZipGlyphs);
  RUN(testBlePrintText);
  RUN(testBleListMatchesDetokenizer);
  RUN(testBleListBreak);
  RUN(testBleSaveLoad);
  RUN(testLoadWithoutMLooksAtFile);
  RUN(testCe158Files);
  RUN(testBleFolders);
  RUN(testBlePaperAndDebug);
  RUN(testMlogmsgLogsLiteralAndStringVariable);
  RUN(testBootHookStagesRomThenSkipsOnReset);
  RUN(testStageQueryIsRecognizedKeyword);
  RUN(testDebugBareWordIsNotAReservedKeyword);
  RUN(testStageDebugIsRecognizedKeyword);
  RUN(testStageBlockChecksumAlgorithmMatchesIndependentComputation);
  RUN(testMlogViewIsRecognized);
  RUN(testMlogVerboseIsRecognized);
  RUN(testMlogQuietIsRecognized);
  RUN(testMlogResetIsRecognized);
  RUN(testSlsExitThenTypingDoesNotConcatenate);
  RUN(testSdlsHidesBlinkingCursorDuringBrowse);
  RUN(testSdlsScrollUpDoesNotCorruptEntryPastScratchOffset);
  RUN(testStrayEnterAfterSlsExitDoesNotRedispatch);
  RUN(testSdloadSelectsAndLoadsFile);
  RUN(testSdloadDirectFilenameLoad);
  RUN(testSdloadMHeaderBrowseSelectsFile);
  RUN(testSdloadMDirectHeaderAddress);
  RUN(testSdloadMExplicitAddressDecimal);
  RUN(testSdloadMExplicitAddressHex);
  RUN(testSdsaveBasicRoundTrip);
  RUN(testSdsaveSdloadWidenedChunkRoundTrip);
  RUN(testSdsaveOverwritePromptNAborts);
  RUN(testSdsaveOverwritePromptYOverwrites);
  RUN(testSdsaveDashYSkipsPrompt);
  RUN(testSdsaveNoArgsRaisesError1);
  RUN(testSdsaveBareSavesAsLastLoaded);
  RUN(testSdsaveMMissingArgsRaisesError1);
  RUN(testSdsaveMCallAddressRoundTrip);
  RUN(testSdloadFileNotFoundRaisesError40);
  RUN(testSdloadUsesLiveProgramStartPointer);
  RUN(testSaveLoadBasicProgramUsesLiveProgramStartPointer);
  RUN(testSdmkdirCreatesDirectory);
  RUN(testSdmkdirFailsIfDirectoryAlreadyExists);
  RUN(testSdrmdirRemovesEmptyDirectory);
  RUN(testSdrmdirFailsOnNonEmptyDirectory);
  RUN(testSdcdAffectsSubsequentFileCommands);
  RUN(testSdlsListsDirectoriesWithDirMarker);
  RUN(testSdpwdStagesCurrentDirectoryResponse);
  RUN(testSdDirectoryCommandsRaiseError1WithoutArgument);
  RUN(testSdloadUppercasesLowercaseFilename);
  RUN(testSdmkdirRejectsNon83ShapedNames);
  RUN(testSdcdDotAndDotDotStillWork);
  RUN(testSdcdMultiSegmentPathValidatesEachSegment);
  RUN(testSdPlusTildeTranslation);
  RUN(testSdrmDeletesWithConfirmation);
  RUN(testSdrmNAbortsDeletion);
  RUN(testSdrmDashYSkipsPrompt);
  RUN(testSdrmMissingFilenameRaisesError1);
  RUN(testSdrmCannotRemoveDirectory);
  RUN(testSdcpCopiesFile);
  RUN(testSdcpMissingSourceRaisesError40);
  RUN(testSdmvMovesFile);
  RUN(testSddfDisplaysFreeAndTotalSpace);
  RUN(testSdmvIntoExistingDirectory);
  RUN(testSdcpIntoExistingDirectory);
  RUN(testSdmvWithDotDotRelativeSource);
  RUN(testSdcpWithAbsoluteDestinationPath);
  RUN(testSdcpOverwritePromptNAborts);
  RUN(testSdcpOverwritePromptYOverwrites);
  RUN(testSdcpDashYSkipsPrompt);
  RUN(testSdmvOverwritePromptNAborts);
  RUN(testSdloadFromAbsolutePath);
  RUN(testSdopenCreatesFileAndListsChannel);
  RUN(testSdopenReusingChannelClosesPrevious);
  RUN(testSdcloseClosesOneAndAll);
  RUN(testSdprintSdinputNumericRoundTrip);
  RUN(testSdopenChannelSurvivesPowman);
  RUN(testSdprintSdinputStringRoundTrip);
  RUN(testSdinputEofFillsZeroAndBlank);
  RUN(testSdskipAdvancesAndRaisesError40PastEnd);
  RUN(testSdChannelCommandsRaiseError1OnMalformedArgument);
  RUN(testSdinputOverlongStringRaisesError42);
  RUN(testInternalCardBasicBootsOnBank0);
  RUN(testBankKeywords);
  RUN(testBankOnDongle);
  RUN(testCe1638VendorFormatAndSwitch);
  RUN(testSdloadBankedSegments);

  if (g_failures == 0) {
    std::printf("All tests passed.\n");
    return 0;
  }
  std::printf("%d test(s) failed.\n", g_failures);
  return 1;
}
