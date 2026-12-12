// Copyright (c) 2026 Paul Chambre. Licensed under the Apache License,
// Version 2.0 -- see LICENSE.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <fstream>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ble_backend.h"
#include "plot_paper.h"
#include "ssh_mock.h"
#include "history_mock.h"

struct kbd_seq;  // RP2350/kbd_seq.h -- see ExpansionMock::kbdChar()

namespace pc1500 {

// Mocks a real expansion-board MCU's command processing (e.g. the
// PC1500-PSOC5 project's RP2350 monitor.c DoCommand()) for a Bus::RomModule
// with a writable data window. Bus calls processCommand() whenever the CPU
// writes to that module's configured instruction address -- same contract
// as the real board's DoCommand()/WriteStatus() protocol (write a command
// byte, poll the same address for a non-BUSY status). Genuinely
// asynchronous (2026-09-17, see processCommand()'s own comment): a
// background thread does the real work while the calling/main thread
// returns immediately, mirroring the real firmware's own core0/core1
// split -- needed so a ROM-side wait loop (HLT/timer-poll or a tight
// busy-loop, either way) has real, multi-instruction-cycle BUSY duration
// to actually exercise, not an already-resolved status the instant it
// checks. SD-card commands are backed by a real directory on the host
// filesystem (setRootDir()) rather than an in-memory list, so the still-stub
// SSAVE/SLOAD/SRM/SDF ROM routines have something real to develop and test
// against -- drop files into that directory and SLS/SLOAD see them; SSAVE
// writes real files there.
// Command/status constants below mirror PC_EXP.h exactly; keep them in
// sync by hand (same caveat as rom_defs.inc's own mirror of PC_EXP.h).
class ExpansionMock {
 public:
  // Root directory standing in for the SD card. Empty (the default) means
  // "no card inserted" -- every SD command below reports EXP_STATUS_ERROR,
  // which is itself a useful state to be able to test. `dir` is used as-is
  // (not created); the caller is responsible for it existing. Resets the
  // current directory (see changeSdDir) back to the root, matching a fresh
  // card insert -- any prior SDCD navigation doesn't carry over.
  void setRootDir(std::filesystem::path dir) {
    rootDir_ = std::move(dir);
    currentDir_ = rootDir_;
  }
  const std::filesystem::path& rootDir() const { return rootDir_; }

  // Current directory, as last set by CHANGE_SD_DIR (or rootDir_ itself if
  // never called) -- every other SD command that takes a bare filename
  // (createSdFile, openSdFileRead, listSdDir, ...) resolves relative to
  // this, matching real emFile's single global FS_ChDir concept (see
  // PC_EXP.h's own comment).
  const std::filesystem::path& currentDir() const { return currentDir_; }

  // Mock "bytes free" fallback for listSdDir's summary line when no real
  // rootDir_ is configured (matches earlier, pre-filesystem behavior);
  // once a rootDir_ is set, GET_SD_FREE_SPACE/the summary line use real
  // std::filesystem::space() numbers instead.
  void setFreeSpaceBytes(uint32_t bytes) { freeSpaceBytes_ = bytes; }
  uint32_t freeSpaceBytes() const { return freeSpaceBytes_; }

  // Simulates a slow real-world SD link for testing ROM/BASIC-side
  // robustness (polling loops, watchdog timeouts, perceived UI
  // responsiveness) without needing real hardware -- see the RP2350
  // Pico2W dongle's own 2026-09 session, where the real SC18IS602B
  // I2C-bridge link turned out to run at only ~5-10KB/s in practice.
  // 0 (default) = unlimited/instant, this mock's original behavior.
  // Applies to every real file read/write's actual transferred byte
  // count (readFromSdFile/writeToSdFile) via a real
  // std::this_thread::sleep_for() -- safe now that command dispatch runs
  // on its own worker thread (see processCommand()'s own comment), so
  // this genuinely holds BUSY for the simulated duration instead of
  // blocking the caller/main thread. Also applies to
  // simulatedFatScanBytes() below, since real hardware's own dominant
  // SDLS cost turned out to be free-space accounting, not file data
  // volume -- see that setter's own comment.
  void setSdRateLimitBytesPerSec(uint32_t bytesPerSec) { sdRateLimitBytesPerSec_ = bytesPerSec; }
  uint32_t sdRateLimitBytesPerSec() const { return sdRateLimitBytesPerSec_; }

  // Real hardware's own SDLS slowness (2026-09 session) traced to FatFs's
  // f_getfree() doing a full FAT-table scan on the first free-space query
  // per mount/boot -- proportional to the card/FAT's own size, not to how
  // many files are listed or their sizes, so it can't be modeled as an
  // ordinary byte-count charge on listSdDir()'s own directory entries.
  // 0 (default) = no simulated scan cost. Charged (at the same simulated
  // rate as setSdRateLimitBytesPerSec()) every time free space is
  // computed -- by both listSdDir()'s own summary line and
  // getSdFreeSpace() -- not just once per mount; this mock doesn't model
  // FatFs's own free-cluster-count caching, so set this to 0 between
  // calls in a test that specifically wants to observe a "second call is
  // fast" pattern.
  void setSimulatedFatScanBytes(uint32_t bytes) { simulatedFatScanBytes_ = bytes; }
  uint32_t simulatedFatScanBytes() const { return simulatedFatScanBytes_; }

  // Starts processing `cmd` against `window` (a module's own writable
  // data-window buffer, indexed from 0 -- i.e. window[0] is
  // EXP_BUFFER_START_PAGE/EXP_BUFFER_START_ADDRESS, window[256] is
  // EXP_SCRATCH_PAGE/0, in PC_EXP.h's own addressing) on a background
  // thread and returns immediately -- mirrors the real RP2350 firmware's
  // own core0-hands-off-to-core1 architecture (2026-09-17; the old,
  // fully-synchronous version couldn't hold BUSY for any real duration,
  // so it never exercised the ROM's own HLT/status-poll wait loop at
  // all). `instructionOffset` is where the status byte lives within
  // `window` (Bus already knows this as m.instructionAddr-m.dataWindowBase).
  // Stamps BUSY into `window` synchronously before returning; see
  // pollStatus() for how a caller observes the real final status once the
  // worker thread reports it, and this class's own .cpp comment for the
  // full synchronization contract.
  void processCommand(uint8_t cmd, std::vector<uint8_t>& window, size_t instructionOffset);

  // The status of whatever command processCommand() most recently began
  // -- Bus::readME0() serves this (not window[instructionOffset] read
  // directly) on every read of a loaded module's instruction address, so
  // a real in-progress delay is genuinely observable as BUSY rather than
  // Bus reading back whatever the worker thread's own writes have gotten
  // to so far. See this class's own .cpp comment for the acquire/release
  // pairing this relies on.
  uint8_t pollStatus() const { return pendingStatus_.load(std::memory_order_acquire); }

  // pollStatus() as the CPU sees it (Bus::readME0()), with the MCU kept to
  // real time (2026-09-27). The emulated CPU runs far faster than real time
  // (a test steps it flat out) while the command runs in real time on its
  // worker thread, so without this a host scheduling delay of a few
  // milliseconds looked like the MCU taking seconds -- long enough for the
  // ROM's bounded waits (EC_WAKE's 65535 polls) to give up, and for tests to
  // fail at random. Here, a BUSY read waits until the command is done or
  // real time has caught up with the emulated time since it started, so
  // the two stay in step as on the real board.
  uint8_t pollStatusPaced();

  // The emulated clock, from Bus::advanceCycles() -- see pollStatusPaced().
  // Also the SSH terminal's turn (2026-10-07): while the TERM action has
  // the window, the session runs about once per emulated millisecond, as
  // the firmware runs it on core1 between commands.
  void advanceCycles(int cycles) {
    emulatedCycles_ += static_cast<uint64_t>(cycles);
    pumpCommands();
    if (sleepOn_ || sleepState_ != SleepState::Awake) stepSleep();
    if (sshWindow_ && (ssh_.terminal() || history_.terminal() || helpTerminal()) &&
        emulatedCycles_ - sshPolledCycles_ >= kSshPollCycles) {
      sshPolledCycles_ = emulatedCycles_;
      ssh_.poll(*sshWindow_, kbdNowMs());
      history_.poll(*sshWindow_, kbdNowMs());  // the command history's browsing, the same way
      helpPoll(*sshWindow_, kbdNowMs());       // HELP's viewer too (2026-11-10)
    }
    if (emulatedCycles_ - screenPolledCycles_ >= kSshPollCycles) {  // as core1, between commands
      screenPolledCycles_ = emulatedCycles_;
      screenPoll();
    }
  }
  static constexpr double kCpuHz = 1300000.0;

  // The external keyboard (2026-10-04): the firmware's own key sequencer
  // (RP2350/kbd_seq.h), timed by the emulated clock, fed from here instead
  // of a BLE keyboard. The ROM's keyboard driver reads its key from the data
  // window's EXP_KBD_KEY byte, which Bus serves from kbdKeyCell(), and its
  // ON count from EXP_KBD_BREAK (kbdBreakCell()). False (nothing queued)
  // without the firmware sources, or for a character it has no key for.
  bool kbdChar(char c);
  bool kbdTap(uint8_t matrixIndex, bool shifted);
  void kbdHold(uint8_t matrixIndex, bool down);
  void kbdBreak();
  // A keyboard's 8-byte HID boot report, mapped as the firmware maps one
  // from a real Bluetooth keyboard (kbd_seq_report()).
  void kbdReport(const uint8_t report[8]);
  bool kbdBusy();
  uint8_t kbdKeyCell();
  uint8_t kbdBreakCell();
  static constexpr size_t kKbdKeyOffset = 0x7EF;    // pc_exp.h EXP_KBD_KEY
  static constexpr size_t kKbdBreakOffset = 0x7F5;  // EXP_KBD_BREAK
  // Their complements, which the driver checks first (EXP_KBD_KEY_CHK,
  // EXP_KBD_BREAK_CHK, 2026-10-13: the card's MCU sleeps between keys).
  static constexpr size_t kKbdKeyChkOffset = 0x7D8;
  static constexpr size_t kKbdBreakChkOffset = 0x7D9;
  // A sleeping card, for the tests: 0-255 makes those four cells all read
  // as that byte, as a bus nobody drives might; -1 (default) serves them.
  void setKbdWindowAsleep(int value) { kbdAsleep_ = value; }
  int kbdWindowAsleep() const { return kbdAsleep_; }

  // Test-only: blocks until whatever command processCommand() most
  // recently started has fully finished. Real ROM/CPU code never needs
  // this -- it always polls pollStatus() instead, the same way real
  // hardware polls the status byte -- but a test calling processCommand()
  // directly (bypassing Bus/the CPU entirely) needs an explicit way to
  // wait for the async result before checking pollStatus().
  void waitUntilIdleForTest();

  ExpansionMock();  // (out of line: zterm_'s type is the .cpp's)
  ~ExpansionMock();

  // ZIP/1500's console (EXP_COMMAND_ZTERM): the transcript the game has
  // printed so far (CR line ends), the seed OPEN hands the game's RANDOM,
  // and a POWMAN sleep and wake as the firmware does it: every SD channel
  // closed and the console's RAM state gone, then the open game's session
  // record (the story's channel, the console state) restored and the story
  // reopened on its channel.
  std::string ztermTranscript() const;
  void setZtermSeed(uint16_t seed);
  void simulatePowmanWake();
  struct ZtermState;

  // STAGE RAM sleep (2026-10-30): the firmware's DORMANT and POWMAN sleep
  // between commands (RP2350/monitor.c, "STAGE RAM sleep" and "POWMAN
  // power-down"), on the emulated clock, so the ROM's and ZIP's wake and
  // wait logic can be tested. Off unless a test turns it on. As there:
  // - It sleeps only with the ROM staged (romStagedVerified()), once DONE
  //   is SLEEPWAIT ms old (MCONF SLEEPWAIT, -1 never) with no command in
  //   flight; a wake with no command within 100 ms sleeps again. A DONE
  //   after HIST_ADD/HIST_BEGIN waits at least kHistorySleepWaitCycles
  //   (monitor.c HISTORY_SLEEP_WAIT_MS).
  // - Going to DORMANT is deaf for a while: a write within
  //   setSleepEntryDeaf() cycles of the sleep's start is lost and wakes
  //   nothing, so it sleeps on (the dongle, 2026-10-30/31: writes 13-47 ms
  //   into a DORMANT entry, and one just after the history floor, never
  //   woke it).
  // - Going to POWMAN, core1 first saves and closes the channels and ZIP's
  //   console (PreparePowman(), setPowmanPrepare() cycles) with the bus
  //   stopped: a write then is lost but latched, and calls the sleep off
  //   (CancelPowman()) -- awake again, AWAKE, the channels and the console
  //   reopened as after a wake (powmanCancels() counts them).
  // - MCONF POWMANDELAY picks the sleep: -1 DORMANT, 0 POWMAN, n DORMANT
  //   and then POWMAN after n seconds asleep.
  // - Asleep, the window isn't served: reads give asleepValue() (or
  //   setAsleepPattern()'s byte for the address), writes are lost, and a
  //   write is also the wake.
  // - DORMANT's wake keeps the window and sets AWAKE kDormantWakeCycles
  //   later. POWMAN's is a reboot: kPowmanPowerUpCycles from the write to
  //   the chip starting, then nothing served for kPowmanBootCycles,
  //   then a cleared window reading AWAKE, and the channels and ZIP's
  //   console back, as simulatePowmanWake(). READY is only ever
  //   kCommandReady's answer (the two-phase wake, pc_exp.h).
  // - The latest write wins (pc_exp.h, 2026-11-01): a write's BUSY stamp
  //   is at once (setStampDelay() for a late one, as when the stamp's DMA
  //   read flash during a log write); the newest command written is
  //   started once the running one is done and forwardCycles (core0
  //   handing it to core1) have passed, and older unstarted ones are
  //   dropped. A command a newer write overtook doesn't publish its status.
  // - Booting, the bus is served before anything is answered: POWMAN's
  //   boot serves at kPowmanBootCycles and answers from kPowmanLoopCycles;
  //   simulateColdBoot() (power-on: main.c's monitor_setup_pio() comes
  //   before the GreenPAK/config/log/CYW43 set-up) serves at
  //   kColdBootServeCycles and answers from kColdBootLoopCycles. Writes
  //   in between are stamped BUSY; the newest is answered.
  // missWakes(n): the next n wakes don't happen (a write that should have
  // woken it doesn't), for the ROM's own timeouts.
  void setSleepEmulation(bool on) { sleepOn_ = on; }
  void setAsleepValue(uint8_t value) { asleepValue_ = value; }
  // A floating bus that isn't the same everywhere (the first dongle: bit 7
  // following A0 at 8000H-8003H): the byte for each window offset.
  void setAsleepPattern(std::function<uint8_t(size_t offset)> pattern) { asleepPattern_ = std::move(pattern); }
  uint8_t asleepValue(size_t offset) const { return asleepPattern_ ? asleepPattern_(offset) : asleepValue_; }
  bool windowServed() const { return sleepState_ == SleepState::Awake || sleepState_ == SleepState::DormantWaking; }
  void windowWriteUnserved(std::vector<uint8_t>& window, size_t instructionOffset);
  void missWakes(int n) { missWakes_ = n; }
  // Power-on (the module's power with the PC-1500's): the MCU's cold boot
  // as above, its RAM state gone -- SD channels, the keyboard loop patched
  // into its ROM image -- and the staged ROM too unless keepStaged (the
  // GreenPAKs and SRAM kept powered). Config, history and the log are in
  // flash and stay.
  void simulateColdBoot(bool keepStaged);
  void setForwardCycles(uint64_t cycles) { forwardCycles_ = cycles; }
  void setStampDelay(uint64_t cycles) { stampDelayCycles_ = cycles; }
  void setPowmanPrepare(uint64_t cycles) { powmanPrepareCycles_ = cycles; }
  int powmanCancels() const { return powmanCancels_; }
  // The first command after a POWMAN wake (or a called-off one) reopens the
  // SDOPEN channels and ZIP's console first (monitor.c "PM reopen"): this
  // long when there was anything to reopen. The dongle, its SD card behind
  // the I2C bridge: ~260 ms with Zork's story (2026-11-01); the card's SPI
  // SD is much quicker.
  void setPowmanReopen(uint64_t cycles) { powmanReopenCycles_ = cycles; }
  // The bug until 2026-11-01 (monitor.c SleepUntilBusTriggerOrAlarm()): with
  // POWMANDELAY n >= 1, a write that ends DORMANT was taken for the n-second
  // alarm -- the write lost, and on to POWMAN.
  void setDormantWakeAsAlarm(bool on) { dormantWakeAsAlarm_ = on; }
  void setSleepEntryDeaf(uint64_t cycles) { sleepEntryDeafCycles_ = cycles; }
  int deafWrites() const { return deafWrites_; }
  int sleepCount() const { return sleepCount_; }
  int powmanCount() const { return powmanCount_; }
  int wakeCount() const { return wakeCount_; }
  bool asleepNow() const { return !windowServed(); }
  static constexpr uint64_t kDormantWakeCycles = 390;   // ~0.3 ms: the wake check (hardware log, 2026-10-30)
  // ~40 ms from the waking write to the reboot (2026-11-01, the dongle: with
  // numbered wakes ~41 ms apart, "W1 71>02 85ms" -- the first command 85 ms
  // after the reboot -- on every POWMAN wake: the write 41 ms after the
  // waking one was lost too, so the reboot came ~40 ms after the edge).
  static constexpr uint64_t kPowmanPowerUpCycles = 52000;
  static constexpr uint64_t kPowmanBootCycles = 2600;   // ~2 ms: the boot to serving the bus (same log)
  static constexpr uint64_t kPowmanLoopCycles = 4810;   // 3.7 ms: ...to answering ("LOOP 3755us", 2026-11-01)
  static constexpr uint64_t kColdBootServeCycles = 6500;    // ~5 ms: power-on to serving (main.c, early)
  static constexpr uint64_t kColdBootLoopCycles = 715000;   // 550 ms: ...to answering ("LOOP 548-553ms")
  static constexpr uint64_t kForwardCycles = 130;           // ~100 us: one command done to the next started
  // PreparePowman(): ZIP's record, the channels saved to flash, the files
  // closed, a log line -- an estimate (not measured): ~10 ms.
  static constexpr uint64_t kPowmanPrepareCycles = 13000;
  static constexpr uint64_t kPowmanReopenCycles = 338000;  // 260 ms: the dongle's "PM reopen" (see setPowmanReopen())
  static constexpr uint64_t kStrayWakeCycles = 130000;  // 100 ms: STRAY_WAKE_TIMEOUT_US
  static constexpr uint64_t kHistorySleepWaitCycles = 130000;  // 100 ms: HISTORY_SLEEP_WAIT_MS
  static constexpr uint64_t kSleepEntryDeafCycles = 65000;     // 50 ms: see setSleepEntryDeaf()

  // PC_EXP.h mirrors -- see that file for the authoritative definitions.
  // 4, not 0, since 2026-09-24 -- a sleeping RP2350 leaves the data window
  // reading 0xFF, and READY must differ from both 0x00 and 0xFF (see the
  // real firmware's pc_exp.h EXP_STATUS_READY/EXP_COMMAND_DONE).
  static constexpr uint8_t kStatusReady = 4;  // kCommandReady's answer only
  static constexpr uint8_t kStatusAwake = 5;  // the MCU up: boot, a wake, kCommandWake's answer
  static constexpr uint8_t kStatusBusy = 1;
  static constexpr uint8_t kStatusSuccess = 2;
  static constexpr uint8_t kStatusEof = 3;  // kCommandSdReadValue only -- see PC_EXP.h's own comment
  static constexpr uint8_t kStatusNotImplemented = 64;
  static constexpr uint8_t kStatusError = 128;

  static constexpr uint8_t kCommandGetSdFreeSpace = 1;
  static constexpr uint8_t kCommandCreateSdFile = 2;
  static constexpr uint8_t kCommandWriteToSdFile = 3;
  static constexpr uint8_t kCommandCloseSdFile = 4;
  static constexpr uint8_t kCommandGetSdFileSize = 5;
  static constexpr uint8_t kCommandReadSdVolumeLabel = 6;
  static constexpr uint8_t kCommandGetSdFileName = 7;
  static constexpr uint8_t kCommandGetSdFileStatus = 8;
  static constexpr uint8_t kCommandFormatSdCard = 9;
  static constexpr uint8_t kCommandOpenSdFileRead = 10;
  static constexpr uint8_t kCommandReadFromSdFile = 11;
  static constexpr uint8_t kCommandListSdDir = 12;
  static constexpr uint8_t kCommandTestDelay = 13;  // diagnostic only, see PC_EXP.h's own comment
  static constexpr uint8_t kCommandRemoveSdFile = 14;
  static constexpr uint8_t kCommandGetSdVolumeSize = 15;
  static constexpr uint8_t kCommandChangeSdDir = 16;
  static constexpr uint8_t kCommandMakeSdDir = 17;
  static constexpr uint8_t kCommandRemoveSdDir = 18;
  static constexpr uint8_t kCommandGetSdCwd = 19;
  static constexpr uint8_t kCommandCopySdFile = 20;
  static constexpr uint8_t kCommandMoveSdFile = 21;
  static constexpr uint8_t kCommandGetSdDfText = 22;
  static constexpr uint8_t kCommandCheckSdCopyMoveDestExists = 23;
  static constexpr uint8_t kCommandSdOpenChannel = 24;
  static constexpr uint8_t kCommandSdCloseChannel = 25;
  static constexpr uint8_t kCommandSdListChannels = 26;
  static constexpr uint8_t kCommandSdWriteValue = 27;
  static constexpr uint8_t kCommandSdReadValue = 28;
  static constexpr uint8_t kCommandSdSkipValues = 29;
  static constexpr uint8_t kCommandSdChannelEof = 31;  // SDEOF(n) (2026-09-30)
  // SDREAD/SDWRITE (2026-10-29): raw bytes at a channel's byte position --
  // pc_exp.h's EXP_COMMAND_SD_READ_BYTES block.
  static constexpr uint8_t kCommandSdReadBytes = 0x3C;
  static constexpr uint8_t kCommandSdWriteBytes = 0x3D;
  static constexpr uint8_t kCommandSdChannelInfo = 0x3E;
  static constexpr int kSdBytesData = 8;
  static constexpr uint32_t kSdPosCurrent = 0xFFFFFFFFu;
  static constexpr uint8_t kSdOpenWrite = 1;  // SD_OPEN_CHANNEL mode: FOR W
  // ZIP/1500's console (2026-10-29): pc_exp.h's EXP_COMMAND_ZTERM, run by
  // the firmware's own zterm.c.
  static constexpr uint8_t kCommandZterm = 0x7D;
  static constexpr uint8_t kZtermOpen = 1;  // its sub-ops: EXP_ZTERM_*
  // Validates+uppercase-folds, in place, the length-prefixed raw name
  // SD_PARSE_QUOTED_NAME (rom.asm) has already staged at window offset 0
  // -- ported from the LH5801 state machine that used to live there (see
  // validateAndFoldSdName's own comment for the full rule). Moved
  // 2026-08-19: pure character classification, much more naturally
  // expressed in C++, and this side already receives the full name for
  // every command that uses one.
  static constexpr uint8_t kCommandValidateSdName = 30;

  // STAGE keyword support (2026-09-23) -- mocks the real board's GreenPAK-
  // driven "Remap" mechanism: normally the 6K ROM region (this module's own
  // `data`) answers every read; STAGE tells the (real) GreenPAK to instead
  // answer that same address range directly from an external SRAM chip,
  // bypassing the ROM image entirely until reverted. Here, `remapActive_`
  // is that same on/off switch, and `sram_` is the mock stand-in for the
  // external chip -- see Bus::readME0/writeME0 for the actual address-range
  // redirection this flag gates (RomModule itself stays unaware of any of
  // this, same as real hardware's own GreenPAK-vs-MCU split). Real
  // PC_EXP.h values, kept in sync by hand like every other constant here.
  static constexpr uint8_t kCommandRomFromMcu = 0x20;
  static constexpr uint8_t kCommandRomFromSram = 0x21;
  static constexpr uint8_t kCommandRomCopyBegin = 0x22;
  static constexpr uint8_t kCommandRomCopyGetBlock = 0x23;
  static constexpr uint8_t kCommandRomCopyFinish = 0x24;
  static constexpr uint8_t kCommandRomGetMode = 0x25;
  // Diagnostic-only on real hardware (logged, never gates STAGE's own
  // outcome) -- mocked as accept-and-succeed, no actual logging needed.
  static constexpr uint8_t kCommandLogBlockChecksum = 0x29;
  static constexpr uint8_t kCommandStageByteMismatch = 0x2A;

  // End-of-keyword marker (2026-09-24) -- the real RP2350 goes DORMANT on
  // this in STAGE RAM mode. The mock has no sleep to model, so it just
  // succeeds; rom.asm sends it from KEYWORD_RETURN and SD_RAISE_ERROR_*.
  static constexpr uint8_t kCommandDone = 0x2C;
  // MLOGMSG (2026-09-24): 'S' + length + characters at window[1]. The
  // mock has no MCU log, so it just records the (truncated) text for
  // tests -- see lastUserLogMessage().
  static constexpr uint8_t kCommandLogUserMessage = 0x2D;

  // MLOG (RP2350 only). The mock keeps just the VERBOSE/QUIET flag and an
  // always-empty log.
  static constexpr uint8_t kCommandLogList = 0x26;
  static constexpr uint8_t kCommandLogClear = 0x27;
  static constexpr uint8_t kCommandLogSetInfoEnabled = 0x28;
  static constexpr uint8_t kCommandLogGetInfoEnabled = 0x2B;

  // Keyword executor (2026-09-25) -- the expansion ROM hands each keyword's
  // raw argument text to the MCU, which parses it and returns actions for
  // the ROM to carry out. Handled by the real firmware's own keywords.c,
  // compiled into this library (see src/bus/CMakeLists.txt).
  static constexpr uint8_t kCommandKeyword = 0x2E;
  static constexpr uint8_t kCommandKeywordContinue = 0x2F;

  // MCONF settings (2026-09-25): byte 0 = setting number, bytes 1-2 = BE
  // value. The mock keeps them in memory (real firmware: flash).
  static constexpr uint8_t kCommandConfigGet = 0x30;
  static constexpr uint8_t kCommandConfigSet = 0x31;
  static constexpr int kConfigCount = 15;  // LED, SLEEPWAIT, LOGSIZE, LOGINFO, LOGGEN, (5 unused), AUTOSTAGE, BLKBD, POWMANDELAY, KBDLAYOUT, HISTORY, BRIDGEINT, TIMESYNC, BLDISP, BLDEBUG -- mcu_config.h
  static constexpr int kConfigTimeSync = 12;
  static constexpr int kConfigBridgeint = 11;  // the dongle's SD bridge INT on GP28 (gpio_user.c: taken)
  static constexpr int kConfigBldisp = 13;  // the screen to a linked peer (screen.c)
  static constexpr int kConfigAutostage = 6;
  static constexpr int kConfigSleepWait = 1;
  static constexpr int kConfigPowmanDelay = 8;
  static constexpr int kConfigBlkbd = 7;
  static constexpr int kConfigHistory = 10;
  // The external keyboard's driver (2026-10-04): ROM1's wait loop, copied
  // to the window by the ROM's boot hook, checked and patched into the ROM
  // image by the firmware's own kbd_loop_install() (RP2350/kbd_seq.h).
  static constexpr uint8_t kCommandKbdInstall = 0x37;
  // BLKBD's pairing (pc_exp.h EXP_COMMAND_KBD_*): answered by a pretend
  // keyboard that's found, asks for 123456, and connects -- one STATUS each.
  static constexpr uint8_t kCommandKbdPair = 0x38;
  static constexpr uint8_t kCommandKbdStatus = 0x39;
  static constexpr uint8_t kCommandKbdStop = 0x3A;
  static constexpr uint8_t kCommandKbdForget = 0x3B;

  // FNSAVE/FNLOAD/STSAVE/STLOAD stores (2026-09-25): the real firmware
  // keeps them in flash (mcu_store.c), the mock in memory. Parameters at
  // window offset kStoreParams: slot, offset (BE), length (BE); data at 0.
  static constexpr uint8_t kCommandStoreErase = 0x32;
  static constexpr uint8_t kCommandStoreWrite = 0x33;
  static constexpr uint8_t kCommandStoreRead = 0x34;
  // BLE (2026-09-27) -- RP2350/pc_exp.h's EXP_COMMAND_BLE_*, answered here
  // by a fake peer (below) instead of a radio.
  static constexpr uint8_t kCommandConfigHostnameGet = 0x35;  // MCONF HOSTNAME
  static constexpr uint8_t kCommandConfigHostnameSet = 0x36;
  static constexpr uint8_t kCommandFlGet = 0x7E;  // the FL store (2026-11-02, fl_store.h)
  static constexpr uint8_t kCommandFlSet = 0x7F;
  static constexpr uint8_t kCommandFlRm = 0x80;
  static constexpr uint8_t kCommandFlList = 0x82;
  static constexpr uint8_t kCommandFlInfo = 0x83;
  static constexpr uint8_t kCommandBleScan = 0x40;
  static constexpr uint8_t kCommandBleConnect = 0x41;
  static constexpr uint8_t kCommandBleConnectName = 0x42;
  static constexpr uint8_t kCommandBleDisconnect = 0x43;
  static constexpr uint8_t kCommandBleText = 0x44;
  static constexpr uint8_t kCommandBleFilePut = 0x45;
  static constexpr uint8_t kCommandBleFileGet = 0x46;
  // Peer-to-peer (2026-09-28) -- pc_exp.h's EXP_COMMAND_BLE_ADVERTISE..DATA_CLOSE.
  static constexpr uint8_t kCommandBleAdvertise = 0x47;
  static constexpr uint8_t kCommandBleStatus = 0x48;
  static constexpr uint8_t kCommandBleOffer = 0x49;
  static constexpr uint8_t kCommandBleWithdraw = 0x4A;
  static constexpr uint8_t kCommandBleOfferGet = 0x4B;
  static constexpr uint8_t kCommandBleAnswer = 0x4C;
  static constexpr uint8_t kCommandBleSend = 0x4D;
  static constexpr uint8_t kCommandBleDataWrite = 0x4E;
  static constexpr uint8_t kCommandBleDataRead = 0x4F;
  static constexpr uint8_t kCommandBleDataClose = 0x50;
  // Peer messaging (2026-09-29) -- EXP_COMMAND_BLE_MSG_SEND..COUNT.
  static constexpr uint8_t kCommandBleMsgSend = 0x51;
  static constexpr uint8_t kCommandBleMsgWait = 0x52;
  static constexpr uint8_t kCommandBleMsgRecv = 0x53;
  static constexpr uint8_t kCommandBleMsgCount = 0x54;
  static constexpr uint8_t kCommandFnBlstat = 0x55;  // the BLSTAT function's value
  static constexpr uint8_t kCommandFnSdeof = 0x56;   // SDEOF(n)'s value
  static constexpr uint8_t kCommandFnSdlof = 0x5D;   // SDLOF(n): the file size (2026-10-29)
  static constexpr uint8_t kCommandFnSdpos = 0x5E;   // SDPOS(n): the SDREAD/SDWRITE position
  static constexpr uint8_t kCommandBlePlot = 0x57;   // the CE-150 stand-in's drawing (2026-09-30)
  // Pairing (2026-10-03, BLE_PROTOCOL.md sec.7) -- EXP_COMMAND_BLE_PAIR_BEGIN..UNPAIR.
  static constexpr uint8_t kCommandBlePairBegin = 0x58;
  static constexpr uint8_t kCommandBlePairConfirm = 0x59;
  static constexpr uint8_t kCommandBlePairAnswer = 0x5A;
  static constexpr uint8_t kCommandBleUnpair = 0x5B;
  static constexpr uint8_t kCommandBleDisplayClear = 0x5C;  // BLCLS: the peer's screen pane (2026-10-18)
  // Wi-Fi (2026-10-06, RP2350/wifi_link.h) -- EXP_COMMAND_WIFI_*, EXP_WIFI_*.
  static constexpr uint8_t kCommandWifiScan = 0x60;
  static constexpr uint8_t kCommandWifiConnect = 0x61;
  static constexpr uint8_t kCommandWifiConnectName = 0x62;
  static constexpr uint8_t kCommandWifiDisconnect = 0x63;
  static constexpr uint8_t kCommandWifiStatus = 0x64;
  static constexpr uint8_t kCommandWifiForget = 0x65;
  static constexpr uint8_t kCommandWifiConfig = 0x7A;    // WFCONFIG's listing (2026-10-18)
  static constexpr uint8_t kCommandFactoryReset = 0x7B;  // ECINIT's erase (2026-10-18)
  // ECUPDATE (2026-11-19, pc_exp.h EXP_COMMAND_FW_*): an update file opened,
  // staged a step at a time, installed; and why one failed (EXP_FW_ERR_*)
  static constexpr uint8_t kCommandFwOpen = 0x91;
  static constexpr uint8_t kCommandFwStage = 0x92;
  static constexpr uint8_t kCommandFwInstall = 0x93;
  static constexpr uint8_t kCommandFwCancel = 0x94;
  static constexpr uint8_t kFwErrOpen = 1, kFwErrNotFw = 2, kFwErrBoard = 3, kFwErrRead = 6, kFwErrCrc = 7,
                           kFwErrState = 9;
  static constexpr size_t kFwStep = 16 * 1024;  // monitor.c FW_STEP
  // The GP* keywords' spare GPIOs (2026-12-09, pc_exp.h EXP_COMMAND_GPIO):
  // the firmware's gpio_user.c over a simulated pin per GPIO (gpioPin()).
  static constexpr uint8_t kCommandGpio = 0x95;
  static constexpr uint8_t kCommandFnGpin = 0x96;   // GPIN(pin)
  static constexpr uint8_t kCommandFnGpadc = 0x97;  // GPADC(pin)
  static constexpr uint8_t kCommandFnBlmsgs = 0x7C;  // the BLMSGS function's value (2026-10-18)
  static constexpr uint8_t kCommandFnWfstat = 0x66;  // the WFSTAT function's value
  // SSH (2026-10-07): EXP_COMMAND_SSH_OPEN..FORGET, 0x68-0x6F -- ssh_mock.h
  static constexpr uint8_t kCommandSshFirst = 0x68, kCommandSshTerm = 0x6C, kCommandSshLast = 0x6F;
  static constexpr uint64_t kSshPollCycles = 1300;  // 1ms
  SshMock& ssh() { return ssh_; }
  // The command history (2026-10-07, MCONF HISTORY): HIST_ADD/HIST_BEGIN, 0x71-0x72 -- history_mock.h
  static constexpr uint8_t kCommandHistAdd = 0x71, kCommandHistBegin = 0x72;
  static constexpr uint8_t kCommandHistClear = 0x88;  // HISTCLR (2026-11-10)
  static constexpr uint8_t kCommandHelp = 0x89;       // HELP (2026-11-10): RP2350/help.c, as the firmware
  // The BLE server's folders (2026-11-13, BLE_PROTOCOL.md "Host folders"):
  // EXP_COMMAND_BLE_DIR/FS, EXP_BLE_FS_ARGS.
  static constexpr uint8_t kCommandBleDir = 0x8A;
  static constexpr uint8_t kCommandBleFs = 0x8B;
  static constexpr uint8_t kCommandBlePaper = 0x8C;  // BLPRTC/BLPRTP/BLCLP: [op] (2026-11-14)
  static constexpr size_t kBleFsArgs = 84;
  // What one DIR answer holds, small so the keywords' paging is tested
  static constexpr size_t kBleDirRoom = 60;
  // The clock from WFCON/BLCON, MCONF TZ (2026-10-08) -- RP2350/time_sync.h
  static constexpr uint8_t kCommandTimeGet = 0x73, kCommandConfigTzGet = 0x74, kCommandConfigTzSet = 0x75;
  static constexpr uint8_t kTimeSourceWifi = 0, kTimeSourceBle = 1;
  HistoryMock& history() { return history_; }
  static constexpr int kWifiSsidMax = 32, kWifiPwMax = 63, kWifiRemembered = 4;
  static constexpr uint8_t kWifiPwNone = 0xFF;
  static constexpr uint8_t kWifiErrFailed = 0, kWifiErrNotFound = 1, kWifiErrBadPassword = 2,
                           kWifiErrNeedPassword = 3, kWifiErrNoneKnown = 4, kWifiErrWep = 5;
  // EXP_BLE_STATUS_*
  static constexpr uint8_t kBleStatusLinked = 0x01, kBleStatusAdvertising = 0x02, kBleStatusOfferIn = 0x04,
                           kBleStatusAnswered = 0x08, kBleStatusAccepted = 0x10, kBleStatusPairAsk = 0x20,
                           kBleStatusServer = 0x40;
  static constexpr int kBleFileArgs = 42;
  static constexpr int kStoreParams = 0x7F0;

  // Banked RAM (2026-11-09) -- pc_exp.h EXP_COMMAND_BANK_*
  static constexpr uint8_t kCommandBankInfo = 0x84, kCommandBankSelect = 0x85, kCommandBankPtrsGet = 0x86,
                           kCommandBankPtrsSet = 0x87;
  static constexpr uint8_t kBankUnknown = 0xFF;
  static constexpr uint8_t kCommandWake = 0xFF;   // the wake's two phases (pc_exp.h EXP_COMMAND_WAKE)
  static constexpr uint8_t kCommandReady = 0xFE;

  // EXP_BLOCK_CHECKSUM_PAGE(7)*256 + EXP_BLOCK_CHECKSUM_ADDRESS(0xFB) -
  // window base -- 2-byte BE per-block checksum GET_BLOCK stamps into the
  // window alongside the payload, same page as kLengthPortOffset, just
  // before it. Matches PC_EXP.h's own EXP_BLOCK_CHECKSUM_ABS layout.
  static constexpr int kBlockChecksumOffset = 0x7FB;

  // Sets the module's own ROM image bytes for STAGE's GET_BLOCK to copy
  // from, and (re)sizes+resets the mock SRAM chip to match (0xFF-filled,
  // matching real RAM's confirmed power-up default -- same convention
  // loadExpansionModule() already uses for a fresh dataWindow). Called by
  // Bus::loadExpansionModule() right after it sets the module's own
  // `data`, so this never needs to be called separately -- mirrors
  // setRootDir()'s own "setter called once at load time" shape.
  // The data window as the module is built (Bus::loadExpansionModule()'s
  // seed): what the firmware's monitor_init_buffer() puts back at a POWMAN
  // wake's boot -- the STAGE copy routine at 0x8400 among it.
  void setWindowSeed(std::vector<uint8_t> seed) { windowSeed_ = std::move(seed); }

  void setRomImage(std::vector<uint8_t> image) {
    kbdLoopInstalled_ = false;
    romImage_ = std::move(image);
    romImageBuilt_ = romImage_;
    sram_.assign(romImage_.size(), 0xFF);
    remapActive_ = false;
    romCopyActive_ = false;
    romCopyBlockIndex_ = 0;
    romStagedVerified_ = false;
    romCopyBeginCount_ = 0;
    resetKeywords();  // a freshly loaded module: its MCU just powered up
  }

  // Mirrors the real firmware's romStagedVerified (monitor.c, 2026-09-24):
  // true only after a ROM_COPY_FINISH whose checksum matched, cleared by
  // BEGIN/ROM_FROM_MCU -- ROM_GET_MODE's second response byte, which the
  // ROM's boot hook and STAGE RAM use to skip re-staging.
  bool romStagedVerified() const { return romStagedVerified_; }

  // A ROM byte KBD_INSTALL has patched in -- Bus serves these instead of
  // the module's loaded image (offset from the module's base). False for
  // any other byte.
  bool kbdLoopByte(size_t offset, uint8_t* value) const {
    if (!kbdLoopInstalled_.load(std::memory_order_acquire)) return false;
    if (offset < kbdLoopOffset_ || offset >= kbdLoopOffset_ + kKbdLoopLen) return false;
    *value = romImage_[offset];
    return true;
  }
  static constexpr size_t kKbdLoopLen = 284;  // kbd_seq.h KBD_LOOP_LEN
  // Test-only: how many ROM_COPY_BEGINs have been processed since the
  // image was loaded -- lets a test confirm a copy was (or wasn't) run.
  int romCopyBeginCount() const { return romCopyBeginCount_; }

  // Test-only: the text of the most recent MLOGMSG, as the real firmware
  // would log it (truncated to 23 characters).
  std::string lastUserLogMessage() const { return lastUserLogMessage_; }

  // Test-only: an MCONF setting's current value (0 = LED, 1 = SLEEPWAIT).
  uint16_t configValue(int id) const { return id >= 0 && id < kConfigCount ? config_[id] : 0; }
  // Test-only: sets one, as if MCONF had saved it before this boot.
  void setConfigValue(int id, uint16_t value) {
    if (id >= 0 && id < kConfigCount) config_[id] = value;
  }

  // Test-only: the fake BLE peer the BL* keywords talk to (2026-09-27). It
  // stands in for the feature-server app: BLSCAN finds the names in
  // blePeers(), a connection is to one of them, TEXT is appended to
  // bleText() (lines end in CR, as sent), and files live in bleFiles().
  // setBleLinkDropAfter(n) makes the link fail once n more file bytes have
  // moved, to test a transfer that dies part-way.
  std::vector<std::string>& blePeers() { return blePeers_; }
  bool bleConnected() const { return bleConnected_; }
  const std::string& bleText() const { return bleText_; }
  void clearBleText() { bleText_.clear(); }
  std::map<std::string, std::vector<uint8_t>>& bleFiles() { return bleFiles_; }
  // Its folders (2026-11-13): bleFiles()' keys are paths from the root,
  // "SUB/NAME"; bleDirs() the directories, the same way; bleCwd() the
  // current directory ("" the root).
  std::set<std::string>& bleDirs() { return bleDirs_; }
  std::string bleCwd() const;
  void setBleLinkDropAfter(long bytes) { bleDropAfter_ = bytes; }

  // Test-only, peer-to-peer (2026-09-28): the fake peer as another PC-1500.
  // Its waits are counted in STATUS checks (one per POLL of the keyword
  // waiting); -1 = never.
  struct BleOffer {
    uint8_t kind = 0;
    uint32_t size = 0;
    std::string name;
    std::vector<uint8_t> data;
  };
  // BLADV: `name` connects to us after `polls` STATUS checks.
  void setBlePeerConnectsAfter(int polls, std::string name) {
    bleConnectAfter_ = polls;
    bleConnectName_ = std::move(name);
  }
  bool bleAdvertising() const { return bleAdvertising_; }
  // BLPUT: the peer answers our offer after `polls` STATUS checks...
  void setBlePeerAnswer(bool accept, int polls) {
    bleAnswerAccept_ = accept;
    bleAnswerAfter_ = polls;
  }
  // ...and what it got: our offer, and (once FILE_END) the bytes.
  const BleOffer& bleReceived() const { return bleReceived_; }
  bool bleWithdrawn() const { return bleWithdrawn_; }
  // BLGET: the peer offers us a file.
  void bleOfferToUs(uint8_t kind, std::string name, std::vector<uint8_t> data) {
    bleOfferIn_ = true;
    bleOfferInFile_ = BleOffer{kind, static_cast<uint32_t>(data.size()), std::move(name), std::move(data)};
  }
  bool bleOfferPending() const { return bleOfferIn_; }
  bool bleOfferRefused() const { return bleRefused_; }

  // Test-only, peer messaging (2026-09-29). A message is value chunks.
  // The peer sends us one, which reaches the inbox after `polls` more
  // MSG_RECV/MSG_COUNT checks (0 = at once) -- a BLRECV that has to wait.
  void bleMessageToUs(std::vector<uint8_t> chunks, int polls = 0) {
    bleIncoming_.push_back({polls, std::move(chunks)});
  }
  // What our BLSENDs sent it, oldest first.
  const std::vector<std::vector<uint8_t>>& bleMessagesSent() const { return bleSent_; }
  // Its inbox is full (ERR BUSY) for the next `sends` BLSEND attempts.
  void setBlePeerInboxFullFor(long sends) { bleBusyFor_ = sends; }

  // The CE-150 stand-in (2026-09-30): the fake peer's paper, what it drew
  // from our PLOT frames -- the emulator's plotter panel shows it while no
  // host Bluetooth link is in use. The frames are split at a 244-byte
  // payload, as the firmware's link does at its MTU.
  PlotPaper& blePaper() { return blePaper_; }
  // Test-only: the same, as lines in quarter steps (RP2350/plotter.h) and
  // where the pen rests; with setBlePeerPlots(false) the peer answers PLOT
  // with ERR UNSUPPORTED.
  using BlePlotLine = PlotPaper::Line;
  std::vector<BlePlotLine> blePlotLines() const { return blePaper_.lines(); }
  void clearBlePlot() {
    blePaper_.clear();
    blePlotFrames_ = 0;
  }
  int blePlotFrames() const { return blePlotFrames_; }
  int32_t blePlotX() const { return blePaper_.penX(); }
  int32_t blePlotY() const { return blePaper_.penY(); }
  uint8_t blePlotPen() const { return blePaper_.pen(); }
  void setBlePeerPlots(bool plots) { blePeerPlots_ = plots; }
  // Test-only: the GP* keywords' pins (2026-12-09). What the firmware set
  // each GPIO to, and what the outside world puts on it: setGpioInput()
  // drives an input (undriven, it reads its pull: up 1, else 0), and
  // setGpioAdc() is what the ADC reads there.
  struct GpioPin {
    bool output = false;  // a driven output (GPOUT), at `level`
    bool level = false;
    uint8_t pull = 0;     // 0 none, 1 up, 2 down
    bool adc = false;     // an ADC input (GPADC)
    bool pwm = false;     // GPPWM running: pwmDuty hundredths of a percent at pwmFreq Hz
    uint16_t pwmDuty = 0;
    uint32_t pwmFreq = 0;
    bool driven = false;  // setGpioInput()
    bool input = false;
    uint16_t adcValue = 0;
  };
  GpioPin gpioPin(uint8_t gpio) const;
  void setGpioInput(uint8_t gpio, bool level);
  void setGpioAdc(uint8_t gpio, uint16_t value);
  // Test-only: an FL store setting as on/off (fl_store.h fl_get_flag()),
  // `dflt` if there's none -- ZIP's ZWRAP.
  bool flFlag(const std::string& key, bool dflt);
  // Test-only: how many times BLCLS cleared the peer's screen pane.
  int bleScreenClears() const { return bleScreenClears_; }
  // The PAPER ops the fake server took (1 print console, 2 print plot, 3 clear plot);
  // a 3 also clears blePaper(). setBlePeerPrints(false): it answers UNSUPPORTED.
  const std::vector<uint8_t>& blePaperOps() const { return blePaperOps_; }
  void setBlePeerPrints(bool prints) { blePeerPrints_ = prints; }
  // FILE_GET's kind (2026-11-16): the file's own (ble_paths.h fileKind()),
  // or with true 0xFF, as an older server that doesn't say.
  void setBleKindUnknown(bool unknown) { bleKindUnknown_ = unknown; }
  // Whether the linked peer says it's a file server (the app), as STATUS's
  // EXP_BLE_STATUS_SERVER: BLGET then fetches from bleFiles() (2026-11-17).
  // Off by default, so the peer-to-peer tests keep their PC-1500.
  void setBlePeerIsServer(bool server) { blePeerIsServer_ = server; }
  // The Screen pane (2026-11-03): the firmware's screen.c, fed by BASIC's
  // buffers (Bus::writeME0 hands over every ME0 write to 7000H-7FFFH, as
  // GreenPAK2 IO12 does), the keywords' SHOW/BROWSE, and ZIP's console;
  // polled about once per emulated millisecond, as core1 polls it.
  void screenWrite(uint16_t addr, uint8_t value);
  // Test-only: the DISPLAY payloads the fake peer took, in order, and the
  // largest it takes.
  const std::vector<std::vector<uint8_t>>& bleDisplay() const { return bleDisplay_; }
  void clearBleDisplay() { bleDisplay_.clear(); }
  void setBleDisplayMax(size_t max) { bleDisplayMax_ = max; }
  // ...and the link dropped and made again, as BLCON would.
  void simulateBleRelink() { bleLinks_++; }
  // Test-only: how many times ECINIT erased everything.
  int factoryResets() const { return factoryResets_; }
  // Test-only: ECUPDATE's installs, and the version of the last one (the
  // real firmware restarts into it; the mock just counts).
  int fwInstalls() const { return fwInstalls_; }
  const std::string& fwInstalledVersion() const { return fwInstalledVersion_; }
  bool fwFileOpen() const { return fwOpen_; }
  // Test-only, the clock (2026-10-08): with a clock, the fake peer is the
  // host app, which BLCON asks for the time (UTC ms, UTC offset in s);
  // without one (the default) it's another PC-1500, which isn't asked.
  void setBlePeerClock(int64_t utcMs, int32_t offsetS) {
    blePeerClock_ = true;
    blePeerUtcMs_ = utcMs;
    blePeerOffsetS_ = offsetS;
  }
  // What SNTP tells WFCON, in place of the host's own clock.
  void setSntpUtcMs(int64_t utcMs) { sntpUtcMs_ = utcMs; }
  // MCONF TZ, as the MCU stores it.
  const std::string& timeZone() const { return timeZone_; }

  // Test-only, Wi-Fi (2026-10-06): the networks a WFSCAN finds, in place of
  // the CYW43's radio. Until a test changes them there's one, "HOST", open:
  // the host's own connection. A connect to one succeeds with its password
  // (any for an open one), and the network is then remembered with it, as
  // the firmware's wifi_store does (kWifiRemembered, the most recent first).
  struct WifiNetwork {
    std::string ssid;
    int rssi;
    std::string security;  // "OPEN", "WPA2", "WPA" or "WEP"
    std::string password;
  };
  std::vector<WifiNetwork>& wifiNetworks() { return wifiNetworks_; }
  const std::string& wifiConnectedSsid() const { return wifiSsid_; }  // "" when not connected
  // The remembered password for `ssid`, or nullptr.
  const std::string* wifiRemembered(const std::string& ssid) const;
  static constexpr const char* kWifiIp = "192.168.1.15";

  // Test-only, pairing (2026-10-03). Every fake peer starts paired, so the
  // other BL* tests connect as before; an unpaired one refuses BLCON with
  // ERR NOT_PAIRED (8). BLPAIR shows kBlePairCode; the peer's user answers
  // after `polls` PAIR_CONFIRM checks (one per POLL of BLPAIR's wait).
  static constexpr const char* kBlePairCode = "123456";
  void setBlePeerPaired(const std::string& name, bool paired);
  bool blePeerPaired(const std::string& name) const;
  void setBlePeerPairAnswer(bool accept, int polls) {
    blePairAccept_ = accept;
    blePairAfter_ = polls;
  }
  // BLADV: `name` (a PC-1500's BLPAIR) asks to pair; STATUS shows the code
  // until PAIR_ANSWER; a Y pairs it and it then connects.
  void bleRequestPairing(std::string name) { blePairFrom_ = std::move(name); }
  int blePairAnswered() const { return blePairAnswered_; }  // -1 none, 0 N, 1 Y

  // A real Bluetooth link in place of the fake peer (2026-09-28): BLE
  // commands, and a BLE transfer's WRITE/READ/CLOSE_SD_FILE, go to it.
  // Null (the default) puts the fake peer back. Safe to call while a
  // command runs; that command finishes with the backend it started with.
  void setBleBackend(std::shared_ptr<BleBackend> backend) {
    std::lock_guard<std::mutex> lock(bleBackendMutex_);
    bleBackend_ = std::move(backend);
    if (bleBackend_) bleBackend_->setName(hostName_);
  }
  // MCONF HOSTNAME -- this emulated PC-1500's name on the BLE link.
  std::string hostName() const {
    std::lock_guard<std::mutex> lock(bleBackendMutex_);
    return hostName_;
  }
  std::shared_ptr<BleBackend> bleBackend() const {
    std::lock_guard<std::mutex> lock(bleBackendMutex_);
    return bleBackend_;
  }

  // Whether the mock GreenPAK's Remap is currently active -- Bus::readME0/
  // writeME0 check this before falling back to the module's own static ROM
  // image, exactly mirroring the priority `tryReadWindow` already has over
  // `tryRead` for the 2K data window.
  bool remapActive() const { return remapActive_; }

  // Bounds-checked SRAM accessors for Bus::readME0/writeME0 -- an
  // out-of-range read returns 0xFF (matching an empty/unmapped socket
  // elsewhere in Bus), an out-of-range write is silently dropped (should
  // never actually happen if the caller's own bankSize math is right, but
  // cheap to guard rather than trust every call site).
  uint8_t sramByte(size_t offset) const { return offset < sram_.size() ? sram_[offset] : 0xFF; }
  void setSramByte(size_t offset, uint8_t value) {
    if (offset < sram_.size()) sram_[offset] = value;
  }

  // Which board this mock is (2026-11-09): the dongle (the default, what
  // every earlier test models) or the internal card (PC1500-RP2354B-BLE-
  // more-RAM). Set through Bus::setInternalCard, which keeps it exclusive
  // with the other 0000H-window options.
  //
  // The card's 128K SRAM sits behind bus 0000H-3FFFH as card GP1's
  // virtual inputs V16-V14 select (GP1-SRAM-InternalCard.gp6; the
  // encodings are GreenPakTester/selftest.c's CARD_SRAM_*): 000 the base
  // 16K, 1bb bank bb+1 (BANK 1-4), 011 the staging window onto the
  // C000H copy. Any other value lands on the SRAM block it names, as the
  // real GP1 drives SRAM AD16-AD14 straight from them. Only that window
  // is modelled from this array: the 4800H-6FFFH windows stay Bus's own
  // extension RAM (setExtRamExtSize), and STAGE's 8800H copy stays sram_.
  // The MCU sets V16-V14 on the command worker thread while the CPU
  // reads through them, hence the atomic (on the real card the LH5801 is
  // waiting on BUSY then anyway).
  enum class Board { Dongle, Card };
  void setBoard(Board board) {
    board_ = board;
    cardV_.store(0, std::memory_order_release);
    gpioReset();  // the board's own spare pins
  }
  Board board() const { return board_; }
  bool isCard() const { return board_ == Board::Card; }

  static constexpr size_t kCardSramSize = 0x20000;  // 128K, eight 16K blocks
  static constexpr int kCardBankCount = 5;           // BANK 0 (the base) and 1-4
  static constexpr uint8_t kCardVStagingWindow = 3;  // 011
  // V16-V14 for BANK n (0-4), or -1.
  static int cardVForBank(int bank) {
    if (bank == 0) return 0;
    if (bank >= 1 && bank < kCardBankCount) return 4 | (bank - 1);
    return -1;
  }
  // The BANK number V16-V14 select, or -1 (the staging window, or a value
  // the firmware never sets).
  static int cardBankForV(uint8_t v) {
    if (v == 0) return 0;
    if (v & 4) return (v & 3) + 1;
    return -1;
  }
  void setCardV(uint8_t v) { cardV_.store(v & 7, std::memory_order_release); }
  uint8_t cardV() const { return cardV_.load(std::memory_order_acquire); }
  // Bus 0000H-3FFFH through the selected block.
  uint8_t cardSramByte(uint16_t addr) const {
    return cardSram_[static_cast<size_t>(cardV()) * 0x4000 + (addr & 0x3FFF)];
  }
  void setCardSramByte(uint16_t addr, uint8_t value) {
    cardSram_[static_cast<size_t>(cardV()) * 0x4000 + (addr & 0x3FFF)] = value;
  }
  // The whole array, for Bus::saveState/loadState and tests.
  std::vector<uint8_t>& cardSram() { return cardSram_; }
  const std::vector<uint8_t>& cardSram() const { return cardSram_; }
  // Each bank's BASIC pointers as the card's flash keeps them (EXP_COMMAND_
  // BANK_PTRS_*), all FF until saved -- the BANK keywords' table. Saved in
  // the state file with the SRAM; a copy, for that and tests.
  std::array<std::array<uint8_t, 4>, kCardBankCount> bankPtrs() const {
    std::lock_guard<std::mutex> lock(bankPtrsMutex_);
    return bankPtrs_;
  }
  void setBankPtrs(const std::array<std::array<uint8_t, 4>, kCardBankCount>& ptrs) {
    std::lock_guard<std::mutex> lock(bankPtrsMutex_);
    bankPtrs_ = ptrs;
  }
  // How many BANK_SELECTs the MCU has done (tests: a raw switch went through the MCU).
  int bankSelects() const { return bankSelects_.load(); }

  // SDOPEN/SDCLOSE/SDINPUT#/SDPRINT#/SDSKIP# -- up to kMaxSdChannels files
  // open at once, numbered 1..kMaxSdChannels (0 is the "close all"
  // sentinel). This mock never sees a BASIC variable name or value --
  // rom.asm resolves those itself and sends/receives opaque "chunk" bytes
  // (['N']+8 raw bytes for numeric, ['S']+1-byte length+that many raw
  // ASCII bytes for string) -- see PC_EXP.h's own comment for the full
  // writeup and the reasoning behind the format.
  static constexpr int kMaxSdChannels = 16;

  // Max length of a single quoted path/name argument -- see PC_EXP.h's own
  // comment. Deliberately separate from kDirNameLen (the SDLS display
  // column width, unrelated). Every SD command accepts a full path now: a
  // plain filename, a relative path ("SUB/FILE.BAS", "../FILE.BAS"), or
  // an absolute one from the SD root ("/SUB/FILE.BAS") -- see
  // resolvePath's own comment.
  static constexpr int kPathArgLen = 40;

  // SDCP/SDMV's wire layout: two fixed kTwoNameSlotLen-byte slots
  // back-to-back at window offset 0 (source, then destination), each
  // shaped like any other quoted-name argument (2-byte BE length + up to
  // kPathArgLen bytes) -- see PC_EXP.h's own comment for why fixed-width.
  static constexpr int kTwoNameSlotLen = 2 + kPathArgLen;

  static constexpr uint8_t kFileStatusClosed = 0;
  static constexpr uint8_t kFileStatusOpenWrite = 1;
  static constexpr uint8_t kFileStatusOpenRead = 2;

  static constexpr int kScratchOffset = 256;  // EXP_SCRATCH_PAGE(1) * 256

  // EXP_LENGTH_PORT_PAGE/ADDRESS -- readFromSdFile/writeToSdFile's 2-byte BE
  // length value, deliberately outside the payload region. Same page as the
  // instruction byte (EXP_INSTRUCTION_PAGE*256+EXP_INSTRUCTION_ADDRESS =
  // 2047, not part of this window/vector -- Bus special-cases that one
  // address), just before it. 2026 session: widened the single-call payload
  // cap from 254 to kMaxTransferLen, moving the length out of page 0 so the
  // whole 4-page payload region can be pure data with no +2 offset.
  static constexpr int kLengthPortOffset = 0x7FD;  // = EXP_LENGTH_PORT_PAGE*256 +
                                                     // EXP_LENGTH_PORT_ADDRESS - window base
  static constexpr int kMaxTransferLen = 1024;      // matches PC_EXP.h's EXP_MAX_TRANSFER_LEN

  static constexpr int kDirNameLen = 16;
  static constexpr int kDirSizeTextLen = 10;
  static constexpr int kDirRecordSize = 30;
  // Summary line rendered right after the last directory entry -- see
  // listSdDir's own comment. 26 matches SLS_LINE_WIDTH (rom.asm) -- the
  // real PC-1500 LCD's own max single-line width (156 dots / 6 per char).
  static constexpr int kSummaryLineLen = 26;
  // (2048 - 1 - 2 - kSummaryLineLen) / kDirRecordSize = 67 -- leaves room
  // for entries *and* the summary line inside the 2K data window (shrunk
  // from 4K when ROM_BASE moved 0x9000->0x8800 to grow the ROM region to
  // 6K, 2026-08-18 session), clear of the instruction byte at its last
  // address. Unchanged by the kLengthPortOffset addition (same slack
  // absorbs the extra 2 reserved bytes -- see PC_EXP.h's own comment).
  // Matches PC_EXP.h's own mirror.
  static constexpr int kDirMaxEntries = 66;  // 67 until 2026-09-25 (keyword action block)

 private:
  // The actual per-command work -- unchanged body from the old
  // synchronous processCommand() this was renamed from; now called only
  // from runCommandAsync() on the worker thread, never directly.
  uint8_t dispatchCommand(uint8_t cmd, std::vector<uint8_t>& window);
  // Worker-thread entry point: runs dispatchCommand(), then publishes the
  // real final status both into *window and pendingStatus_ (release
  // order) -- see processCommand()'s own .cpp comment for the full
  // synchronization contract this pairs with.
  void runCommandAsync(uint8_t cmd, std::vector<uint8_t>* window, size_t instructionOffset);

  // Sleeps for bytes/sdRateLimitBytesPerSec_ (real wall-clock time -- see
  // setSdRateLimitBytesPerSec()'s own comment for why that's safe here)
  // if a rate limit is set; a no-op (0 == unlimited) otherwise. Called
  // from dispatchCommand()'s own worker thread, never the caller's.
  void throttleForBytes(uint32_t bytes) const;

  std::atomic<uint8_t> pendingStatus_{kStatusAwake};
  // pollStatusPaced(): when the command in flight started, in emulated
  // cycles and real time; the worker signals doneCv_ when it finishes.
  uint64_t emulatedCycles_ = 0;
  // The kbd*() sequencer: made on first use (kbdState()); the host's FIFO
  // thread and the emulation both reach it, hence the mutex.
  std::unique_ptr<::kbd_seq, void (*)(::kbd_seq*)> kbd_{nullptr, nullptr};
  std::mutex kbdMutex_;
  int kbdAsleep_ = -1;  // setKbdWindowAsleep()
  ::kbd_seq* kbdState();
  uint32_t kbdNowMs() const { return static_cast<uint32_t>(emulatedCycles_ * 1000 / 1300000); }
  uint64_t commandStartCycles_ = 0;
  std::chrono::steady_clock::time_point commandStartTime_;
  std::mutex doneMutex_;
  std::condition_variable doneCv_;
  std::thread worker_;
  // The dispatch (see the sleep model's comment): on the emulation thread,
  // except workerDone_, which the worker sets, and newerWrite_, under
  // doneMutex_ with the status it decides on.
  void pumpCommands();
  bool commandInFlight() const { return workerActive_ || pendingCmd_ >= 0; }
  void startCommand(uint8_t cmd);
  int pendingCmd_ = -1;             // the newest command written and not started
  bool newerWrite_ = false;         // a write since the running command started
  uint64_t stampDelayCycles_ = 0, stampDueCycles_ = 0;
  bool workerActive_ = false;
  std::atomic<bool> workerDone_{false};
  uint8_t activeCmd_ = 0;
  uint64_t nextStartCycles_ = 0;    // forwardCycles_ after the last answer
  uint64_t answerFromCycles_ = 0;   // a boot's loop start
  uint64_t forwardCycles_ = kForwardCycles;
  std::vector<uint8_t>* cmdWindow_ = nullptr;
  size_t cmdInstr_ = 0;
  bool coldBoot_ = false;           // PowmanBooting is a cold boot (simulateColdBoot())
  uint32_t sdRateLimitBytesPerSec_ = 0;
  uint32_t simulatedFatScanBytes_ = 0;

  static void formatSizeText(uint32_t value, std::vector<uint8_t>& window, size_t offset,
                              int width);
  static void writeText(const std::string& text, std::vector<uint8_t>& window, size_t offset,
                         int width);
  static std::string readLengthPrefixedString(const std::vector<uint8_t>& window,
                                               size_t offset = 0);
  static void writeLengthPrefixedString(const std::string& text, std::vector<uint8_t>& window,
                                         size_t offset);

  // '+' is this project's typable stand-in for a real FAT short name's '~'
  // (the PC-1500 keyboard has no '~' key) -- see validateAndFoldSdName's
  // own comment. Every SD command now enforces uppercase 8.3 shape on its
  // own argument, so '+' can never legitimately appear in a name for any
  // other reason: the swap is unconditional and unambiguous in both
  // directions, unlike '-' (a legal FAT 8.3 character that could collide
  // with a real hyphenated name). convertPlusToTilde is applied to any name
  // arriving from the wire before it touches the real filesystem (inside
  // resolvePath); convertTildeToPlus is applied to any real on-disk name
  // before it's staged back onto the wire (listSdDir, getSdCwd).
  static std::string convertPlusToTilde(const std::string& name);
  static std::string convertTildeToPlus(const std::string& name);

  // Validates `name` (untrusted, straight off the wire) and resolves it to
  // a real path, or returns an empty path if `name` is unsafe (raw Windows
  // separators/drive letters, or would resolve outside rootDir_) or no
  // rootDir_ is configured. `name` may be a plain filename (resolved
  // against currentDir_), a relative path with '.'/'..'/multiple
  // components (e.g. "SUB/DIR", "../OTHER"), or an absolute one starting
  // with '/' (resolved against rootDir_ -- "/" itself means the SD root).
  // Every SD command goes through this now (SDLOAD/SDSAVE/SDRM/SDCD/
  // SDMKDIR/SDRMDIR/SDCP/SDMV's own source and, via
  // resolveCopyOrMoveDestination below, destination too) -- previously
  // plain-filename commands (resolvePath) and directory commands
  // (resolveDirPath) had separate, near-duplicate implementations; merged
  // once both needed the same relative+absolute path support. The
  // weakly_canonical containment check below is the primary defense
  // against escaping the sandbox (not just defense in depth) -- this is a
  // local dev tool, not network-exposed, but a ROM bug writing/deleting
  // files outside the intended sandbox directory would be a bad surprise
  // worth deliberately preventing.
  std::filesystem::path resolvePath(const std::string& name) const;

  // For SDCP/SDMV's destination argument: resolves `destArg` via
  // resolvePath, then -- if that resolves to an *existing directory* --
  // returns (that directory)/srcBasename instead, matching Unix cp/mv's
  // own "copy/move INTO a directory" behavior. `srcBasename` is the
  // source's own filename component (SDCP/SDMV's source is itself a full
  // path now, so this is its resolved path's .filename(), not the raw
  // argument). Returns an empty path if destArg doesn't resolve.
  std::filesystem::path resolveCopyOrMoveDestination(const std::string& srcBasename,
                                                       const std::string& destArg) const;

  uint8_t listSdDir(std::vector<uint8_t>& window);
  uint8_t getSdFreeSpace(std::vector<uint8_t>& window);
  uint8_t getSdVolumeSize(std::vector<uint8_t>& window);
  uint8_t createSdFile(std::vector<uint8_t>& window);
  uint8_t openSdFileRead(std::vector<uint8_t>& window);
  uint8_t writeToSdFile(std::vector<uint8_t>& window);
  uint8_t readFromSdFile(std::vector<uint8_t>& window);
  uint8_t closeSdFile(std::vector<uint8_t>& window);
  uint8_t bleCommand(uint8_t cmd, std::vector<uint8_t>& window);
  uint8_t wifiCommand(uint8_t cmd, std::vector<uint8_t>& window);
  uint8_t wifiJoin(const WifiNetwork* net, const std::string& ssid, const std::string& password,
                   std::vector<uint8_t>& window);
  // keywords.c's kw_reset() (what the keywords remember between statements).
  void resetKeywords();
  uint8_t bleWrite(std::vector<uint8_t>& window);
  uint8_t bleRead(std::vector<uint8_t>& window);
  uint8_t bleClose();
  bool bleMoved(size_t bytes);
  uint8_t getSdFileSize(std::vector<uint8_t>& window);
  uint8_t getSdFileStatus(std::vector<uint8_t>& window);
  uint8_t getSdFileName(std::vector<uint8_t>& window);
  uint8_t removeSdFile(std::vector<uint8_t>& window);
  uint8_t readSdVolumeLabel(std::vector<uint8_t>& window);
  uint8_t formatSdCard(std::vector<uint8_t>& window);
  uint8_t changeSdDir(std::vector<uint8_t>& window);
  uint8_t makeSdDir(std::vector<uint8_t>& window);
  uint8_t removeSdDir(std::vector<uint8_t>& window);
  uint8_t getSdCwd(std::vector<uint8_t>& window);
  uint8_t copySdFile(std::vector<uint8_t>& window);
  uint8_t moveSdFile(std::vector<uint8_t>& window);
  uint8_t getSdDfText(std::vector<uint8_t>& window);
  uint8_t checkSdCopyMoveDestExists(std::vector<uint8_t>& window);
  uint8_t openSdChannel(std::vector<uint8_t>& window);
  uint8_t closeSdChannel(std::vector<uint8_t>& window);
  uint8_t listSdChannels(std::vector<uint8_t>& window);
  uint8_t sdChannelBytes(uint8_t cmd, std::vector<uint8_t>& window);
  uint8_t sdChannelInfo(std::vector<uint8_t>& window);
  uint8_t ztermCommand(std::vector<uint8_t>& window);
  std::unique_ptr<ZtermState> zterm_;
  uint8_t writeSdValue(std::vector<uint8_t>& window);
  uint8_t readSdValue(std::vector<uint8_t>& window);
  uint8_t skipSdValues(std::vector<uint8_t>& window);
  uint8_t romFromMcu(std::vector<uint8_t>& window);
  uint8_t romFromSram(std::vector<uint8_t>& window);
  uint8_t romCopyBegin(std::vector<uint8_t>& window);
  uint8_t romCopyGetBlock(std::vector<uint8_t>& window);
  uint8_t romCopyFinish(std::vector<uint8_t>& window);
  uint8_t romGetMode(std::vector<uint8_t>& window);
  uint8_t logBlockChecksum(std::vector<uint8_t>& window);
  uint8_t stageByteMismatch(std::vector<uint8_t>& window);
  // Closes channels_[index] if open -- shared by closeSdChannel (one or
  // "all") and openSdChannel (reusing an already-open number).
  void closeSdChannelAt(int index);
  // Validates+uppercase-folds, in place, the length-prefixed raw name at
  // window offset 0 -- every SD command's name argument is a full path (a
  // plain filename, a relative path with '/'/'.'/'..' components, or an
  // absolute one starting with '/' from the SD root), so each
  // '/'-separated segment must independently be <=8 characters,
  // optionally followed by '.' and <=3 more, with at most one '.' --
  // except a segment that is exactly "." or "..", always allowed through
  // untouched. '+' needs no special handling here -- it's an ordinary
  // character for shape-counting purposes; the actual '+'<->'~'
  // translation happens later, in resolvePath/resolveDirPath. Returns
  // kStatusSuccess (window already updated in place) or kStatusError
  // (shape violation -- rom.asm's SD_PARSE_QUOTED_NAME maps this onto the
  // same "malformed" Carry-set exit it always had).
  uint8_t validateAndFoldSdName(std::vector<uint8_t>& window);

  // STAGE/Remap mock state -- see setRomImage()/remapActive()/sramByte()'s
  // own comments above.
  std::vector<uint8_t> romImage_;
  std::vector<uint8_t> sram_;
  // The GP* keywords' simulated pins (gpioPin()), written on the command
  // worker thread; gpioReset() gives gpio_user.c this board's list.
  void gpioReset();
  mutable std::mutex gpioMutex_;
  std::array<GpioPin, 48> gpio_{};
  // The internal card -- see setBoard(). Real SRAM powers up 0xFF.
  Board board_ = Board::Dongle;
  std::atomic<uint8_t> cardV_{0};
  std::vector<uint8_t> cardSram_ = std::vector<uint8_t>(kCardSramSize, 0xFF);
  mutable std::mutex bankPtrsMutex_;
  std::array<std::array<uint8_t, 4>, kCardBankCount> bankPtrs_ = [] {
    std::array<std::array<uint8_t, 4>, kCardBankCount> a{};
    for (auto& p : a) p.fill(0xFF);
    return a;
  }();
  std::atomic<int> bankSelects_{0};
  bool remapActive_ = false;
  bool romCopyActive_ = false;
  int romCopyBlockIndex_ = 0;
  bool romStagedVerified_ = false;
  int romCopyBeginCount_ = 0;
  // setSleepEmulation(): state, on the main (emulation) thread only.
  enum class SleepState { Awake, Dormant, PowmanPreparing, Powman, DormantWaking, PowmanBooting };
  void reopenAfterPowmanPrepare();
  void stepSleep();
  void enterSleep(bool powman);
  uint16_t powmanDelay() const;
  bool sleepOn_ = false;
  // The dongle asleep (2026-11-01, PEEK from a program after a sleep):
  // &87DA and &87FF read 253, &8001 229 -- the bus floating, not 0xFF.
  uint8_t asleepValue_ = 0xFD;
  std::function<uint8_t(size_t)> asleepPattern_;
  uint64_t powmanPrepareCycles_ = kPowmanPrepareCycles;
  uint64_t powmanReopenCycles_ = kPowmanReopenCycles;
  bool reopenPending_ = false;  // the next command reopens first
  bool dormantWakeAsAlarm_ = false;
  bool powmanLatched_ = false;
  int powmanCancels_ = 0;
  SleepState sleepState_ = SleepState::Awake;
  bool sleepRequested_ = false;    // DONE seen, no command since
  uint64_t sleepRequestedCycles_ = 0;
  bool awaitingFirst_ = false;     // woken, no command yet (the stray-wake rule)
  uint64_t wokeCycles_ = 0;        // READY set, for the stray-wake rule
  uint64_t sleepEventCycles_ = 0;  // the wake's end (READY) or DORMANT's POWMAN time
  std::vector<uint8_t>* sleepWindow_ = nullptr;
  size_t sleepInstr_ = 0;
  int missWakes_ = 0;
  bool historyAdded_ = false, sleepAfterHistory_ = false;  // HISTORY_SLEEP_WAIT_MS
  uint64_t sleepEnteredCycles_ = 0;
  uint64_t sleepEntryDeafCycles_ = kSleepEntryDeafCycles;
  int deafWrites_ = 0;
  int sleepCount_ = 0, powmanCount_ = 0, wakeCount_ = 0;
  std::string lastUserLogMessage_;
  bool logInfoEnabled_ = false;
  uint16_t config_[kConfigCount] = {1, 0, 100, 0, 0, 0, 0, 0, 0xFFFF, 33, 1, 1, 1, 0, 0};  // mcu_config.c's defaults (POWMANDELAY -1, KBDLAYOUT 33 = US, HISTORY on, BRIDGEINT on, TIMESYNC on, BLDISP off, BLDEBUG off)
  std::atomic<bool> kbdLoopInstalled_{false};
  std::vector<uint8_t> windowSeed_;  // setWindowSeed()
  std::vector<uint8_t> romImageBuilt_;  // romImage_ before KBD_INSTALL: the firmware's flash copy
  int kbdPairStep_ = -1;  // -1: no pairing; then SEARCHING, CODE, CONNECTED
  size_t kbdLoopOffset_ = 0;
  // The fake Wi-Fi -- see wifiNetworks().
  std::vector<WifiNetwork> wifiNetworks_ = {{"HOST", -40, "OPEN", ""}};
  std::vector<WifiNetwork> wifiFound_;  // the last scan, strongest first
  std::vector<std::pair<std::string, std::string>> wifiKnown_;  // ssid, password; most recent first
  std::string wifiSsid_;
  SshMock ssh_;
  HistoryMock history_;
  std::vector<uint8_t>* sshWindow_ = nullptr;  // the data window, from the TERM command
  uint64_t sshPolledCycles_ = 0;
  // The fake BLE peer -- see blePeers().
  std::vector<std::string> blePeers_ = {"MARVIN"};
  bool bleConnected_ = false;
  std::string bleText_;
  std::map<std::string, std::vector<uint8_t>> bleFiles_;
  std::set<std::string> bleDirs_;
  std::vector<std::string> bleCwdNames_;
  uint8_t bleFolders(uint8_t cmd, std::vector<uint8_t>& window);
  enum class BleXfer { kNone, kPut, kGet } bleXfer_ = BleXfer::kNone;
  std::string bleXferName_;
  std::vector<uint8_t> bleXferData_;
  size_t bleXferPos_ = 0;
  bool bleXferFailed_ = false;
  long bleDropAfter_ = -1;
  // Peer-to-peer (see the test-only accessors above). A routed transfer
  // takes over WRITE/READ/CLOSE_SD_FILE (pc_exp.h); an unrouted one moves
  // its bytes with the BLE DATA_* commands.
  bool bleRouted_ = true;
  bool bleXferP2p_ = false;  // a BLPUT's transfer: lands in bleReceived_
  std::string bleLinkedName_;
  bool bleAdvertising_ = false;
  int bleConnectAfter_ = -1;
  std::string bleConnectName_;
  bool bleOfferOut_ = false, bleAnswered_ = false, bleAccepted_ = false;
  bool bleAnswerAccept_ = false;
  int bleAnswerAfter_ = -1;
  BleOffer bleReceived_;
  bool bleWithdrawn_ = false;
  bool bleOfferIn_ = false;
  BleOffer bleOfferInFile_;
  bool bleRefused_ = false;
  // peer messaging: in transit (polls to go), the inbox, what we sent
  std::deque<std::pair<int, std::vector<uint8_t>>> bleIncoming_;
  std::deque<std::vector<uint8_t>> bleInbox_;
  std::vector<std::vector<uint8_t>> bleSent_;
  long bleBusyFor_ = 0;
  bool bleRecvHasDeadline_ = false;
  std::chrono::steady_clock::time_point bleRecvDeadline_;
  void bleDeliver();  // moves arrived messages from bleIncoming_ to the inbox
  // the CE-150 stand-in's drawing (see blePaper())
  PlotPaper blePaper_;
  int blePlotFrames_ = 0;
  bool blePeerPlots_ = true;
  int bleScreenClears_ = 0;
  std::vector<uint8_t> blePaperOps_;
  bool blePeerPrints_ = true;
  bool bleKindUnknown_ = false;
  bool blePeerIsServer_ = false;
  std::vector<std::vector<uint8_t>> bleDisplay_;
  void screenReset();  // screen_init(): a fresh MCU's RAM
  void screenPoll();
  // HELP's viewer (RP2350/help.h), run in TERM's window as the history's.
  bool helpTerminal() const;
  void helpPoll(std::vector<uint8_t>& window, uint32_t nowMs);
  std::recursive_mutex screenMutex_;  // screen.c's state: the worker's keywords, the emulation's bus
  std::mutex screenPollMutex_;        // one sender at a time
  uint64_t screenPolledCycles_ = 0;
  size_t bleDisplayMax_ = 240;
  uint32_t bleLinks_ = 0;  // counts the fake peer's links: its session(), for ZIP's mirror
  std::string bleLastHost_;  // BLCON with no name connects to it (2026-10-18)
  int factoryResets_ = 0;
  // ECUPDATE (2026-11-19): what monitor.c's FwOpen()/FwStage() keep
  uint8_t fwCommand(uint8_t cmd, std::vector<uint8_t>& window);
  std::vector<uint8_t> fwImage_;
  std::string fwVersion_;
  uint32_t fwImageCrc_ = 0, fwCrc_ = 0;
  size_t fwDone_ = 0;
  bool fwOpen_ = false, fwStaged_ = false;
  int fwInstalls_ = 0;
  std::string fwInstalledVersion_;
  bool blePeerClock_ = false;
  int64_t blePeerUtcMs_ = 0;
  int32_t blePeerOffsetS_ = 0;
  int64_t sntpUtcMs_ = -1;          // -1: the host's clock
  std::string timeZone_ = "UTC";    // MCONF TZ (mcu_config.h's default)
  std::set<std::string> bleUnpaired_;  // upper-cased names
  std::string blePairing_;             // a BLPAIR under way, with this peer
  bool blePairAccept_ = true;
  int blePairAfter_ = 0;
  std::string blePairFrom_;            // a pairing asked of our BLADV
  int blePairAnswered_ = -1;
  mutable std::mutex bleBackendMutex_;
  std::shared_ptr<BleBackend> bleBackend_;
  std::string hostName_ = "PC-1500 EMU";  // the firmware's default is "PC-1500"
  std::vector<uint8_t> flFlash_ = std::vector<uint8_t>(8192, 0xFF);  // the FL store's two sectors (kept across simulateColdBoot())
  // slot 0: function keys (1 sector), slot 1: state (9 sectors) -- sizes as
  // in the firmware's flash_layout.h; erased flash reads 0xFF
  // FNSAVE's, STSAVE's, and (the card's) STSAVE ALL's other banks: slots 0, 1 and 11
  std::vector<uint8_t> stores_[3] = {std::vector<uint8_t>(4096, 0xFF), std::vector<uint8_t>(9 * 4096, 0xFF),
                                    std::vector<uint8_t>(16 * 4096, 0xFF)};
  static constexpr uint8_t kStoreSlotStbanks = 11;  // pc_exp.h EXP_STORE_SLOT_STBANKS
  // The window of the keyword command in progress, for runKeywordCommand().
  std::vector<uint8_t>* kwWindow_ = nullptr;
  static uint8_t runKeywordCommand(uint8_t cmd, void* ctx);

  std::filesystem::path rootDir_;
  // Defaults to rootDir_ whenever that's (re)set -- see setRootDir's own
  // comment. Always an absolute path under rootDir_, never a bare relative
  // fragment, so resolvePath can just join a name onto it directly.
  std::filesystem::path currentDir_;
  uint32_t freeSpaceBytes_ = 2122343;

  // Single open-file state -- matches main.c's own globals exactly (one
  // file open at a time, not a handle table), since that's what
  // SDLOAD/SDSAVE's own established ROM protocol assumes. Entirely
  // separate from channels_ below (SDOPEN/etc.'s own real handle table) --
  // the two mechanisms don't interact.
  std::fstream openFile_;
  std::string openFileName_;
  uint8_t fileStatus_ = kFileStatusClosed;
  uint32_t bytesWrittenTotal_ = 0;  // matches main.c's fileEnd

  // SDOPEN/SDCLOSE/SDINPUT#/SDPRINT#/SDSKIP#'s own real multi-file state --
  // index i holds channel (i+1). name_ is kept only for listSdChannels'
  // own display; readPos_ is the persistent SDINPUT#/SDSKIP# cursor,
  // deliberately independent of the file's own internal position (which
  // writeSdValue moves to the end and back on every SDPRINT# call).
  struct SdChannel {
    std::fstream file;
    std::string name;
    std::filesystem::path path;  // as resolved at SDOPEN
    bool isOpen = false;
    bool writable = false;  // SDOPEN ... FOR W
    uint32_t readPos = 0;
    uint32_t bytePos = 0;  // SDREAD/SDWRITE's, apart from readPos
  };
  std::array<SdChannel, kMaxSdChannels> channels_;
};

}  // namespace pc1500
