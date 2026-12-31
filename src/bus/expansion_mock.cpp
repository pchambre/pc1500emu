// Copyright (c) 2026 Paul Chambre. Licensed under the Apache License,
// Version 2.0 -- see LICENSE.
#include "expansion_mock.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
#include "basic_xlate.h"
#include "ce158_file.h"
#include "ble_paths.h"
#include "fl_store.h"
#include "fw_update.h"
#include "gpio_user.h"
#include "help.h"
#include "kbd_seq.h"
#include "keywords.h"
#include "plotter.h"
#include "screen.h"
#include "time_zone.h"
#include "zterm.h"
#endif

namespace pc1500 {

#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
static fl_flash_t flStore(std::vector<uint8_t>& sectors);
#endif

// ZIP/1500's console: the firmware's zterm.c over a vector for the
// transcript. The session record a POWMAN sleep keeps is zt itself plus the
// story's path (the firmware: the transcript ring's header sector).
struct ExpansionMock::ZtermState {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  zterm_t zt{};
  zterm_t saved{};
  // The game to the Screen pane (screen.c), as zterm_session.c
  zt_mirror_t mirror{}, mirrorPending{};
  uint32_t mirrorGen = 0;
#endif
  std::vector<uint8_t> text;
  uint16_t seed = 0x1234;
  std::filesystem::path storyPath;
  std::vector<uint8_t>* flFlash = nullptr;  // the FL store's: the console's settings are there
  // A prompt's F1 (2026-11-02): the current directory, as zterm_session.c
  // reads it.
  std::filesystem::path cwd;
  struct Entry {
    std::string name;
    bool dir;
    uint64_t size;
  };
  std::vector<Entry> dir;
};


namespace fs = std::filesystem;

void ExpansionMock::formatSizeText(uint32_t value, std::vector<uint8_t>& window, size_t offset,
                                    int width) {
  for (int i = 0; i < width; i++) window[offset + i] = static_cast<uint8_t>(' ');
  int i = width;
  do {
    i--;
    window[offset + i] = static_cast<uint8_t>('0' + (value % 10));
    value /= 10;
  } while (value != 0 && i > 0);
}

void ExpansionMock::writeText(const std::string& text, std::vector<uint8_t>& window,
                               size_t offset, int width) {
  for (int i = 0; i < width; i++) {
    window[offset + i] = (i < static_cast<int>(text.size())) ? static_cast<uint8_t>(text[i])
                                                               : static_cast<uint8_t>(' ');
  }
}

// Mirrors main.c's own StringFromBuffer convention: 2-byte BE length at
// window[offset], then that many raw ASCII bytes right after.
std::string ExpansionMock::readLengthPrefixedString(const std::vector<uint8_t>& window,
                                                      size_t offset) {
  if (window.size() < offset + 2) return {};
  uint16_t len = (static_cast<uint16_t>(window[offset]) << 8) | window[offset + 1];
  std::string s;
  for (uint16_t i = 0; i < len && offset + 2 + i < window.size(); i++) {
    s += static_cast<char>(window[offset + 2 + i]);
  }
  return s;
}

// Mirrors main.c's EXP_COMMAND_GET_SD_FILE_NAME/READ_SD_VOLUME_LABEL
// responses: a 1-byte length followed by that many raw ASCII bytes,
// staged at EXP_SCRATCH_PAGE (window[kScratchOffset..]).
void ExpansionMock::writeLengthPrefixedString(const std::string& text, std::vector<uint8_t>& window,
                                               size_t offset) {
  uint8_t len = static_cast<uint8_t>(std::min<size_t>(text.size(), 255));
  if (offset >= window.size()) return;
  window[offset] = len;
  for (uint8_t i = 0; i < len && offset + 1 + i < window.size(); i++) {
    window[offset + 1 + i] = static_cast<uint8_t>(text[i]);
  }
}

std::string ExpansionMock::convertPlusToTilde(const std::string& name) {
  std::string result = name;
  for (char& c : result) {
    if (c == '+') c = '~';
  }
  return result;
}

std::string ExpansionMock::convertTildeToPlus(const std::string& name) {
  std::string result = name;
  for (char& c : result) {
    if (c == '~') c = '+';
  }
  return result;
}

// `name` is untrusted, straight off the wire from whatever's running on
// the LH5801 -- resolve it and confirm it stays inside rootDir_ before
// ever touching the filesystem. This is a local dev tool, not
// network-exposed, but a ROM bug (or a fuzz test) writing/deleting files
// outside the intended sandbox directory would be a bad surprise worth
// deliberately preventing.
//
// `name` may be a plain filename (resolved against currentDir_, SDCD's
// own state), a relative path with '.'/'..'/multiple components (e.g.
// "SUB/DIR", "../OTHER"), or an absolute one starting with '/' (resolved
// against rootDir_ instead -- a bare "/" means the SD root itself). This
// used to be two near-duplicate functions (resolvePath, plain filenames
// only; resolveDirPath, relative paths for SDCD/MKDIR/RMDIR but no
// absolute support) -- merged once SDLOAD/SDSAVE/SDRM/SDCP/SDMV all
// needed the same relative+absolute support resolveDirPath already had
// for directories, matching rom.asm's SD_PARSE_QUOTED_NAME, which already
// validates 8.3 shape per '/'-segment for every one of these commands
// uniformly regardless of what the destination command actually does
// with the result.
//
// The weakly_canonical containment check below is the *primary* defense
// against escaping the sandbox (not just defense in depth) -- it
// correctly handles arbitrarily nested "up and down" traversal via
// fs::path's own lexically_normal() first.
fs::path ExpansionMock::resolvePath(const std::string& name) const {
  if (rootDir_.empty() || name.empty()) return {};
  std::string translated = convertPlusToTilde(name);
  if (translated.find('\\') != std::string::npos) return {};  // no raw Windows separators
  if (translated.find(':') != std::string::npos) return {};   // e.g. a drive letter

  fs::path base;
  std::string rest = translated;
  if (rest.front() == '/') {
    base = rootDir_;
    rest = rest.substr(1);
  } else {
    base = currentDir_;
  }
  fs::path candidate = rest.empty() ? base : (base / rest).lexically_normal();
  std::error_code ec;
  fs::path canonicalRoot = fs::weakly_canonical(rootDir_, ec);
  if (ec) return {};
  fs::path canonicalCandidate = fs::weakly_canonical(candidate, ec);
  if (ec) return {};

  const auto& rootStr = canonicalRoot.native();
  const auto& candStr = canonicalCandidate.native();
  if (candStr.size() < rootStr.size() || candStr.compare(0, rootStr.size(), rootStr) != 0) {
    return {};  // would escape the sandbox root (e.g. ".." from the root itself)
  }
  return candidate;
}

// For SDCP/SDMV's destination argument: resolves destArg via resolvePath,
// then -- if that resolves to an *existing directory* -- returns (that
// directory)/srcBasename instead, matching Unix cp/mv's own "copy/move
// INTO a directory" behavior.
fs::path ExpansionMock::resolveCopyOrMoveDestination(const std::string& srcBasename,
                                                      const std::string& destArg) const {
  fs::path resolved = resolvePath(destArg);
  if (resolved.empty()) return {};
  std::error_code ec;
  if (fs::is_directory(resolved, ec) && !ec) {
    return resolved / srcBasename;
  }
  return resolved;
}

void ExpansionMock::throttleForBytes(uint32_t bytes) const {
  if (sdRateLimitBytesPerSec_ == 0 || bytes == 0) return;
  double seconds = static_cast<double>(bytes) / static_cast<double>(sdRateLimitBytesPerSec_);
  std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
}

// Real per-command work, unchanged from the old synchronous processCommand()
// this was renamed from -- now called from a background thread (see
// processCommand()'s own comment) instead of directly from Bus::writeME0(),
// so a case that genuinely blocks for a while (kCommandTestDelay's real
// sleep) no longer freezes the GUI/emulation loop.
uint8_t ExpansionMock::dispatchCommand(uint8_t cmd, std::vector<uint8_t>& window) {
  switch (cmd) {
    case kCommandListSdDir:
      return listSdDir(window);
    case kCommandGetSdFreeSpace:
      return getSdFreeSpace(window);
    case kCommandGetSdVolumeSize:
      return getSdVolumeSize(window);
    case kCommandCreateSdFile:
      return createSdFile(window);
    case kCommandOpenSdFileRead:
      return openSdFileRead(window);
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
    // A BASIC program's SAVE/LOAD passes through the firmware's own
    // basic_xlate (2026-10-01): files hold the CE-150's E6xx codes, the
    // program in memory this module's E1Cx ones unless a CE-150 is there.
    case kCommandWriteToSdFile: {
      if (basic_xlate_mode() != BASIC_XLATE_OFF) {
        uint16_t n = static_cast<uint16_t>(window[kLengthPortOffset] << 8 | window[kLengthPortOffset + 1]);
        n = basic_xlate_write(window.data(), n);
        window[kLengthPortOffset] = static_cast<uint8_t>(n >> 8);
        window[kLengthPortOffset + 1] = static_cast<uint8_t>(n);
        if (n == 0) return kStatusSuccess;  // held back for the next chunk
      }
      return writeToSdFile(window);
    }
    case kCommandReadFromSdFile: {
      // ce158_file (2026-12-30) ends a CE-158 file's bytes at its length
      struct Raw {
        ExpansionMock* mock;
        std::vector<uint8_t>* window;
      } raw{this, &window};
      uint8_t status = ce158_load_read(
          window.data(), window.data() + kLengthPortOffset,
          [](void* ctx) {
            auto* r = static_cast<Raw*>(ctx);
            return r->mock->readFromSdFile(*r->window);
          },
          &raw);
      if (status == kStatusSuccess && basic_xlate_mode() == BASIC_XLATE_LOAD) {
        uint16_t n = static_cast<uint16_t>(window[kLengthPortOffset] << 8 | window[kLengthPortOffset + 1]);
        n = basic_xlate_read(window.data(), n);
        window[kLengthPortOffset] = static_cast<uint8_t>(n >> 8);
        window[kLengthPortOffset + 1] = static_cast<uint8_t>(n);
      }
      return status;
    }
    case kCommandCloseSdFile: {
      const bool whole = ce158_load_end();  // false: a CE-158 file shorter than its header says
      if (basic_xlate_flush(window.data())) {
        window[kLengthPortOffset] = 0;
        window[kLengthPortOffset + 1] = 1;
        writeToSdFile(window);
      }
      basic_xlate_end();
      const uint8_t status = closeSdFile(window);
      return whole ? status : kStatusError;
    }
#else
    case kCommandWriteToSdFile:
      return writeToSdFile(window);
    case kCommandReadFromSdFile:
      return readFromSdFile(window);
    case kCommandCloseSdFile:
      return closeSdFile(window);
#endif
    case kCommandGetSdFileSize:
      return getSdFileSize(window);
    case kCommandGetSdFileStatus:
      return getSdFileStatus(window);
    case kCommandGetSdFileName:
      return getSdFileName(window);
    case kCommandRemoveSdFile:
      return removeSdFile(window);
    case kCommandReadSdVolumeLabel:
      return readSdVolumeLabel(window);
    case kCommandFormatSdCard:
      return formatSdCard(window);
    case kCommandChangeSdDir:
      return changeSdDir(window);
    case kCommandMakeSdDir:
      return makeSdDir(window);
    case kCommandRemoveSdDir:
      return removeSdDir(window);
    case kCommandGetSdCwd:
      return getSdCwd(window);
    case kCommandCopySdFile:
      return copySdFile(window);
    case kCommandMoveSdFile:
      return moveSdFile(window);
    case kCommandGetSdDfText:
      return getSdDfText(window);
    case kCommandCheckSdCopyMoveDestExists:
      return checkSdCopyMoveDestExists(window);
    case kCommandSdOpenChannel:
      return openSdChannel(window);
    case kCommandSdCloseChannel:
      return closeSdChannel(window);
    case kCommandSdListChannels:
      return listSdChannels(window);
    case kCommandSdWriteValue:
      return writeSdValue(window);
    case kCommandSdReadValue:
      return readSdValue(window);
    case kCommandSdSkipValues:
      return skipSdValues(window);
    case kCommandSdReadBytes:
    case kCommandSdWriteBytes:
      return sdChannelBytes(cmd, window);
    case kCommandSdChannelInfo:
      return sdChannelInfo(window);
    case kCommandZterm:
      return ztermCommand(window);
    case kCommandSdChannelEof: {  // nothing left past SDINPUT#'s own position
      uint8_t channel = window[0];
      if (channel < 1 || channel > kMaxSdChannels || !channels_[channel - 1].isOpen) return kStatusError;
      SdChannel& ch = channels_[channel - 1];
      ch.file.clear();
      ch.file.seekg(0, std::ios::end);
      window[0] = static_cast<uint32_t>(ch.file.tellg()) <= ch.readPos ? 1 : 0;
      return kStatusSuccess;
    }
    case kCommandValidateSdName:
      return validateAndFoldSdName(window);
    case kCommandRomFromMcu:
      return romFromMcu(window);
    case kCommandRomFromSram:
      return romFromSram(window);
    case kCommandRomCopyBegin:
      return romCopyBegin(window);
    case kCommandRomCopyGetBlock:
      return romCopyGetBlock(window);
    case kCommandRomCopyFinish:
      return romCopyFinish(window);
    case kCommandKbdPair:
      if (!config_[kConfigBlkbd]) return kStatusError;
      kbdPairStep_ = 0;
      return kStatusSuccess;
    case kCommandKbdStatus: {
      static const char kName[] = "MOCK KEYBOARD";
      static const char kCode[] = "123456";
      std::fill(window.begin(), window.begin() + 36, 0);  // +35: the kind, 0 = classic
      window[32] = 0xFF;  // BLKBD ?'s SET_PROTOCOL answer: none
      int step = kbdPairStep_ < 0 ? 3 : kbdPairStep_++;
      window[0] = step == 0 ? 1 : step == 1 ? 3 : step == 2 ? 4 : 0;  // EXP_KBD_SEARCHING, CODE, CONNECTED, NONE
      if (step == 1) {
        window[1] = 6;
        std::copy(kCode, kCode + 6, window.begin() + 2);  // one array: two "123456" literals needn't be the same
      }
      if (step == 2) {
        window[8] = sizeof kName - 1;
        std::copy(kName, kName + sizeof kName - 1, window.begin() + 9);
        kbdPairStep_ = -1;
      }
      return kStatusSuccess;
    }
    case kCommandKbdStop:
    case kCommandKbdForget:
      kbdPairStep_ = -1;
      return kStatusSuccess;
    case kCommandKbdInstall:
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
      // monitor.c's EXP_COMMAND_KBD_INSTALL: the same check and patch.
      if (romImage_.size() < 0x14 ||
          kbd_loop_install(window.data(), romImage_.data(), static_cast<uint32_t>(romImage_.size()), nullptr) !=
              KBD_LOOP_OK)
        return kStatusError;
      kbdLoopOffset_ = static_cast<size_t>(((romImage_[0x11] << 8) | romImage_[0x12]) - 0x8800);
      kbdLoopInstalled_.store(true, std::memory_order_release);
      romStagedVerified_ = false;  // a staged copy doesn't have it
      return kStatusSuccess;
#else
      return kStatusNotImplemented;
#endif
    case kCommandRomGetMode:
      return romGetMode(window);
    case kCommandLogBlockChecksum:
      return logBlockChecksum(window);
    case kCommandStageByteMismatch:
      return stageByteMismatch(window);
    case kCommandTestDelay: {
      // Diagnostic only -- see PC_EXP.h's own comment and the real
      // firmware's DoCommand() case. Runs on processCommand()'s own
      // background thread (2026-09-17), so a real sleep here genuinely
      // holds BUSY for the requested duration without freezing the GUI/
      // emulation loop -- matches the real MCU-side sleep_ms() this
      // command performs on real hardware, letting the ROM-side DOSTUFF
      // keyword's own wait/poll loop be exercised against a real,
      // human-observable delay instead of instant resolution.
      uint8_t seconds = window[0];  // EXP_BUFFER_START_ABS
      if (seconds == 0) seconds = 1;
      std::this_thread::sleep_for(std::chrono::seconds(seconds));
      return kStatusSuccess;
    }
    case kCommandWake:  // the wake's two phases (pc_exp.h EXP_COMMAND_WAKE)
      return kStatusAwake;
    case kCommandReady:
      return kStatusReady;
    case kCommandDone:
      return kStatusSuccess;
    case kCommandLogUserMessage: {
      if (window.size() < 3 || window[1] != 'S') return kStatusError;
      size_t len = (std::min<size_t>)(window[2], 23);  // MCU_LOG_MSG_MAX
      if (3 + len > window.size()) return kStatusError;
      lastUserLogMessage_.assign(reinterpret_cast<const char*>(&window[3]), len);
      return kStatusSuccess;
    }
    case kCommandKeyword:
    case kCommandKeywordContinue:
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
      // The real firmware's keyword executor -- see keywords.h. Its nested
      // commands run straight through dispatchCommand() on this same
      // worker thread, so none of their statuses reach pollStatus().
      if (window.size() < 2048) return kStatusError;
      kwWindow_ = &window;
      return kw_command(cmd, window.data(), &ExpansionMock::runKeywordCommand, this);
#else
      return kStatusNotImplemented;
#endif
    case kCommandFnBlstat:  // keywords as BASIC functions (2026-09-29): BLSTAT, SDEOF(n)
    case kCommandFnSdeof:
    case kCommandFnSdlof:
    case kCommandFnSdpos:
    case kCommandFnWfstat:
    case kCommandFnBlmsgs:
    case kCommandFnGpin:
    case kCommandFnGpadc:
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
      if (window.size() < 2048) return kStatusError;
      kwWindow_ = &window;
      return kw_function(cmd, window.data(), &ExpansionMock::runKeywordCommand, this);
#else
      return kStatusNotImplemented;
#endif
    case kCommandGpio:
      // the GP* keywords' pins (2026-12-09) -- the firmware's gpio_user.c
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
      return gpio_user_command(window.data());
#else
      return kStatusNotImplemented;
#endif
    case kCommandLogList:
      // MLOG VIEW (2026-11-18): HELP's viewer over the log, as the
      // firmware's. No MCU log here: just its count.
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
      sshWindow_ = &window;
      return help_view_command(window.data(), 1, [](uint16_t, char*) -> const char* { return "0 ENTRIES"; });
#else
      return kStatusNotImplemented;
#endif
    case kCommandConfigGet:
      if (window[0] >= kConfigCount) return kStatusError;
      window[1] = static_cast<uint8_t>(config_[window[0]] >> 8);
      window[2] = static_cast<uint8_t>(config_[window[0]]);
      return kStatusSuccess;
    case kCommandConfigSet:
      if (window[0] >= kConfigCount) return kStatusError;
      config_[window[0]] = static_cast<uint16_t>((window[1] << 8) | window[2]);
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
      gpio_user_refresh();  // BRIDGEINT/BLDISP may have just taken a GP* pin (monitor.c)
#endif
      return kStatusSuccess;
    case kCommandStoreErase:
    case kCommandStoreWrite:
    case kCommandStoreRead: {
      const uint8_t* p = &window[kStoreParams];
      if (p[0] > 1 && !(p[0] == kStoreSlotStbanks && isCard())) return kStatusError;
      std::vector<uint8_t>& store = stores_[p[0] == kStoreSlotStbanks ? 2 : p[0]];
      size_t offset = (p[1] << 8) | p[2], len = (p[3] << 8) | p[4];
      if (cmd == kCommandStoreErase) {
        std::fill(store.begin(), store.end(), 0xFF);
        return kStatusSuccess;
      }
      if (len == 0 || len > 2048 || offset + len > store.size()) return kStatusError;
      if (cmd == kCommandStoreWrite) {
        if (offset % 256) return kStatusError;
        for (size_t i = 0; i < len; i++) store[offset + i] &= window[i];  // flash: bits only clear
      } else {
        std::copy(store.begin() + offset, store.begin() + offset + len, window.begin());
      }
      return kStatusSuccess;
    }
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
    case kCommandFlGet:
    case kCommandFlSet:
    case kCommandFlRm:
    case kCommandFlList:
    case kCommandFlInfo: {
      // the FL store -- the firmware's fl_store.c over flFlash_
      fl_flash_t flash = flStore(flFlash_);
      return fl_command(&flash, cmd, window.data());
    }
#endif
    case kCommandConfigHostnameGet: {
      std::string name = hostName();
      window[0] = static_cast<uint8_t>(name.size());
      std::copy(name.begin(), name.end(), window.begin() + 1);
      return kStatusSuccess;
    }
    case kCommandConfigHostnameSet: {
      // mcu_config_set_hostname()'s rules: 1-15 printable characters, no quotes
      size_t len = window[0];
      if (len == 0 || len > 15) return kStatusError;
      std::string name(window.begin() + 1, window.begin() + 1 + static_cast<long>(len));
      for (char c : name)
        if (c < 0x20 || c > 0x7E || c == '"') return kStatusError;
      std::shared_ptr<BleBackend> ble;
      {
        std::lock_guard<std::mutex> lock(bleBackendMutex_);
        hostName_ = name;
        ble = bleBackend_;
      }
      if (ble) ble->setName(name);
      return kStatusSuccess;
    }
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
    // The clock (2026-10-08) -- RP2350/time_sync.c's, with the fake peer's
    // or the host's clock in place of the app's and SNTP's.
    case kCommandTimeGet: {
      int64_t utcMs;
      int32_t offsetS;
      if (config_[kConfigTimeSync] == 0) return kStatusError;
      if (window[0] == kTimeSourceBle) {
        if (auto ble = bleBackend()) {
          if (!ble->hostTime(&utcMs, &offsetS)) return kStatusError;
        } else {
          if (!bleConnected_ || !blePeerClock_) return kStatusError;
          utcMs = blePeerUtcMs_;
          offsetS = blePeerOffsetS_;
        }
      } else if (window[0] == kTimeSourceWifi) {
        char canonical[TZ_NAME_MAX + 1];
        tz_zone_t zone;
        if (wifiSsid_.empty() ||
            !tz_find(timeZone_.c_str(), static_cast<uint8_t>(timeZone_.size()), canonical, &zone))
          return kStatusError;
        utcMs = sntpUtcMs_ >= 0 ? sntpUtcMs_
                                : std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count();
        offsetS = tz_offset_at(&zone, utcMs / 1000);
      } else {
        return kStatusError;
      }
      int64_t local = utcMs + static_cast<int64_t>(offsetS) * 1000;
      tz_clock_bytes(local >= 0 ? (local + 500) / 1000 : -((-local + 500) / 1000), window.data());
      return kStatusSuccess;
    }
    case kCommandConfigTzGet:
      window[0] = static_cast<uint8_t>(timeZone_.size());
      std::copy(timeZone_.begin(), timeZone_.end(), window.begin() + 1);
      return kStatusSuccess;
    case kCommandConfigTzSet: {
      char canonical[TZ_NAME_MAX + 1];
      tz_zone_t zone;
      if (window[0] > TZ_NAME_MAX ||
          !tz_find(reinterpret_cast<const char*>(window.data() + 1), window[0], canonical, &zone))
        return kStatusError;
      for (const char* c = canonical; *c; c++)
        if (*c < 0x20 || *c > 0x7E || *c == '"') return kStatusError;
      timeZone_ = canonical;
      return kStatusSuccess;
    }
#endif
    case kCommandBleScan:
    case kCommandBleConnect:
    case kCommandBleConnectName:
    case kCommandBleDisconnect:
    case kCommandBleText:
    case kCommandBleFilePut:
    case kCommandBleFileGet:
    case kCommandBleAdvertise:
    case kCommandBleStatus:
    case kCommandBleOffer:
    case kCommandBleWithdraw:
    case kCommandBleOfferGet:
    case kCommandBleAnswer:
    case kCommandBleSend:
    case kCommandBleDataWrite:
    case kCommandBleDataRead:
    case kCommandBleDataClose:
    case kCommandBleMsgSend:
    case kCommandBleMsgWait:
    case kCommandBleMsgRecv:
    case kCommandBleMsgCount:
    case kCommandBlePlot:
    case kCommandBlePairBegin:
    case kCommandBlePairConfirm:
    case kCommandBlePairAnswer:
    case kCommandBleUnpair:
    case kCommandBleDisplayClear:
    case kCommandBleDir:
    case kCommandBleFs:
    case kCommandBlePaper:
      return bleCommand(cmd, window);
    case kCommandWifiScan:
    case kCommandWifiConnect:
    case kCommandWifiConnectName:
    case kCommandWifiDisconnect:
    case kCommandWifiStatus:
    case kCommandWifiForget:
    case kCommandWifiConfig:
      return wifiCommand(cmd, window);
    case kCommandFactoryReset:  // the real firmware restarts after it
      factoryResets_++;
      return kStatusSuccess;
    case kCommandFwOpen:
    case kCommandFwStage:
    case kCommandFwInstall:
    case kCommandFwCancel:
      return fwCommand(cmd, window);
    case kCommandLogClear:
      return kStatusSuccess;
    case kCommandLogSetInfoEnabled:
      logInfoEnabled_ = window[0] != 0;
      return kStatusSuccess;
    case kCommandLogGetInfoEnabled:
      window[0] = logInfoEnabled_ ? 1 : 0;
      return kStatusSuccess;
    // Banked RAM (2026-11-09, pc_exp.h EXP_COMMAND_BANK_*): the card's
    // GP1 V16-V14 and the pointers its flash keeps; the dongle has none.
    case kCommandBankInfo: {
      int bank = cardBankForV(cardV());
      window[0] = isCard() && bank >= 0 ? static_cast<uint8_t>(bank) : kBankUnknown;
      window[1] = isCard() ? kCardBankCount : 0;
      return kStatusSuccess;
    }
    case kCommandBankSelect:
    case kCommandBankPtrsGet:
    case kCommandBankPtrsSet: {
      if (!isCard() || window[0] >= kCardBankCount) return kStatusError;
      uint8_t bank = window[0];
      std::lock_guard<std::mutex> lock(bankPtrsMutex_);
      if (cmd == kCommandBankSelect) {
        bankSelects_++;
        setCardV(static_cast<uint8_t>(cardVForBank(bank)));
      } else if (cmd == kCommandBankPtrsGet) {
        std::copy(bankPtrs_[bank].begin(), bankPtrs_[bank].end(), window.begin());
      } else {
        std::copy(window.begin() + 1, window.begin() + 5, bankPtrs_[bank].begin());
      }
      return kStatusSuccess;
    }
    default:
      if (cmd == 0x67 || cmd == 0x70) return ssh_.pingCommand(cmd, window, !wifiSsid_.empty());  // WFPING
      if (cmd == kCommandHelp) {  // HELP (2026-11-10)
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
        sshWindow_ = &window;
        return help_command(window.data());
#else
        return kStatusNotImplemented;
#endif
      }
      if (cmd == kCommandHistClear) {  // HISTCLR (2026-11-10): works with HISTORY=0 too
        history_.clear();
        return kStatusSuccess;
      }
      if (cmd == kCommandHistAdd || cmd == kCommandHistBegin) {  // the command history (2026-10-07)
        if (cmd == kCommandHistBegin) sshWindow_ = &window;
        return history_.command(cmd, window, config_[kConfigHistory] != 0);
      }
      if (cmd >= kCommandSshFirst && cmd <= kCommandSshLast) {  // SSH (2026-10-07)
        if (cmd == kCommandSshTerm) sshWindow_ = &window;
        return ssh_.command(cmd, window, !wifiSsid_.empty(), rootDir_, hostName());
      }
      // Matches DoCommand()'s own default: case -- every command this
      // mock doesn't implement (TEST_COPY_STRING, the MLOG commands, ...)
      // reports NOT_IMPLEMENTED rather than silently succeeding, so ROM
      // code relying on a real result fails loudly.
      return kStatusNotImplemented;
  }
}

// Ported from main.c's EXP_COMMAND_LIST_SD_DIR case: 2-byte BE count, then
// per-entry kDirNameLen-byte space-padded/truncated name +
// kDirSizeTextLen-byte pre-rendered decimal text (back-to-back with the
// name so the ROM can blit both in one DISP_N_CHARS0 call) + 4-byte BE
// binary size trailing, starting at window[0]. A summary line
// (kSummaryLineLen bytes, plain text) follows right after the last entry
// -- e.g. "3 FILES 23051B 2122343F". SLS (rom.asm) hardcodes the offset
// for a fixed-size listing rather than reading the real count and
// locating it generally, since the LH5801 has no multiply instruction.
uint8_t ExpansionMock::listSdDir(std::vector<uint8_t>& window) {
  uint16_t count = 0;
  uint64_t totalBytes = 0;
  if (!rootDir_.empty()) {
    std::error_code ec;
    // currentDir_, not always rootDir_ -- SDLS must reflect SDCD's own
    // state, same as every other command resolvePath already honors (see
    // that function's own comment). This mock previously always listed
    // the root regardless of any prior SDCD; found and fixed alongside
    // this same directory-listing change.
    for (const auto& entry : fs::directory_iterator(currentDir_, ec)) {
      if (count >= kDirMaxEntries) break;
      bool isDir = entry.is_directory();
      if (!isDir && !entry.is_regular_file()) continue;  // skip anything else (dangling symlinks, ...)
      size_t entryOffset = 2 + static_cast<size_t>(count) * kDirRecordSize;
      if (entryOffset + kDirRecordSize > window.size()) break;
      std::string name = convertTildeToPlus(entry.path().filename().string());
      uint64_t size = 0;
      if (!isDir) {
        size = entry.file_size(ec);
        if (ec) continue;
      }
      for (int i = 0; i < kDirNameLen; i++) {
        window[entryOffset + i] = (i < static_cast<int>(name.size()))
                                       ? static_cast<uint8_t>(name[i])
                                       : static_cast<uint8_t>(' ');
      }
      if (isDir) {
        // Right-justified "<DIR>" in the size-text field, same column
        // numeric sizes occupy -- matches main.c's own convention exactly
        // (kept in sync by hand, same caveat as everywhere else in this
        // file).
        static constexpr char kDirText[] = "<DIR>";
        constexpr int kDirTextLen = sizeof(kDirText) - 1;
        for (int i = 0; i < kDirSizeTextLen; i++) {
          window[entryOffset + kDirNameLen + i] = static_cast<uint8_t>(' ');
        }
        for (int i = 0; i < kDirTextLen; i++) {
          window[entryOffset + kDirNameLen + kDirSizeTextLen - kDirTextLen + i] =
              static_cast<uint8_t>(kDirText[i]);
        }
      } else {
        formatSizeText(static_cast<uint32_t>(size), window, entryOffset + kDirNameLen,
                        kDirSizeTextLen);
      }
      size_t binOffset = entryOffset + kDirNameLen + kDirSizeTextLen;
      window[binOffset + 0] = static_cast<uint8_t>(size >> 24);
      window[binOffset + 1] = static_cast<uint8_t>(size >> 16);
      window[binOffset + 2] = static_cast<uint8_t>(size >> 8);
      window[binOffset + 3] = static_cast<uint8_t>(size);
      if (!isDir) totalBytes += size;
      count++;
    }
  }
  if (window.size() >= 2) {
    window[0] = static_cast<uint8_t>(count >> 8);
    window[1] = static_cast<uint8_t>(count & 0xFF);
  }
  size_t summaryOffset = 2 + static_cast<size_t>(count) * kDirRecordSize;
  if (summaryOffset + kSummaryLineLen <= window.size()) {
    uint32_t freeBytes = freeSpaceBytes_;
    if (!rootDir_.empty()) {
      std::error_code ec;
      fs::space_info info = fs::space(rootDir_, ec);
      if (!ec) freeBytes = static_cast<uint32_t>(info.available);
    }
    std::string summary =
        std::to_string(count) + " FILES " + std::to_string(totalBytes) + "B " +
        std::to_string(freeBytes) + "F";
    writeText(summary, window, summaryOffset, kSummaryLineLen);
    throttleForBytes(simulatedFatScanBytes_);
  }
  return kStatusSuccess;
}

uint8_t ExpansionMock::getSdFreeSpace(std::vector<uint8_t>& window) {
  if (rootDir_.empty() || window.size() < 4) return kStatusError;
  std::error_code ec;
  fs::space_info info = fs::space(rootDir_, ec);
  if (ec) return kStatusError;
  uint32_t v = static_cast<uint32_t>(info.available);
  window[0] = static_cast<uint8_t>(v >> 24);
  window[1] = static_cast<uint8_t>(v >> 16);
  window[2] = static_cast<uint8_t>(v >> 8);
  window[3] = static_cast<uint8_t>(v);
  throttleForBytes(simulatedFatScanBytes_);
  return kStatusSuccess;
}

uint8_t ExpansionMock::getSdVolumeSize(std::vector<uint8_t>& window) {
  if (rootDir_.empty() || window.size() < 4) return kStatusError;
  std::error_code ec;
  fs::space_info info = fs::space(rootDir_, ec);
  if (ec) return kStatusError;
  uint32_t v = static_cast<uint32_t>(info.capacity);
  window[0] = static_cast<uint8_t>(v >> 24);
  window[1] = static_cast<uint8_t>(v >> 16);
  window[2] = static_cast<uint8_t>(v >> 8);
  window[3] = static_cast<uint8_t>(v);
  return kStatusSuccess;
}

// ECUPDATE (2026-11-19): monitor.c's FwOpen/FwStage/FwInstall, with the
// file read into memory instead of staged in flash. This board is the card
// or the Pico 2 W dongle, as setBoard() says.
uint8_t ExpansionMock::fwCommand(uint8_t cmd, std::vector<uint8_t>& window) {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  auto fail = [&](uint8_t why) {
    fwOpen_ = fwStaged_ = false;
    window[0] = why;
    return kStatusError;
  };
  auto put32 = [&](size_t at, uint32_t v) {
    for (int i = 0; i < 4; i++) window[at + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
  };
  switch (cmd) {
    case kCommandFwOpen: {
      fwOpen_ = fwStaged_ = false;
      std::string name = readLengthPrefixedString(window);
      fs::path path = name.empty() ? fs::path() : resolvePath(name);
      std::ifstream in(path, std::ios::binary);
      if (path.empty() || !in) return fail(kFwErrOpen);
      std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      fw_header_t h;
      if (file.size() < FW_HEADER_SIZE || !fw_header_parse(file.data(), &h) ||
          file.size() != FW_HEADER_SIZE + h.image_len)
        return fail(kFwErrNotFw);
      const uint8_t here = isCard() ? FW_BOARD_CARD : FW_BOARD_PICO2W;
      if (h.board != here) {
        window[1] = h.board;
        return fail(kFwErrBoard);
      }
      fwImage_.assign(file.begin() + FW_HEADER_SIZE, file.end());
      fwVersion_ = h.version;
      fwImageCrc_ = h.image_crc;
      fwCrc_ = 0;
      fwDone_ = 0;
      fwOpen_ = true;
      window[0] = h.board;
      std::fill(window.begin() + 1, window.begin() + 1 + FW_VERSION_LEN, 0);
      std::copy(fwVersion_.begin(), fwVersion_.end(), window.begin() + 1);
      put32(9, static_cast<uint32_t>(fwImage_.size()));
      return kStatusSuccess;
    }
    case kCommandFwStage: {
      if (!fwOpen_) return fail(kFwErrState);
      size_t n = std::min(kFwStep, fwImage_.size() - fwDone_);
      fwCrc_ = fw_crc32(fwCrc_, fwImage_.data() + fwDone_, n);
      fwDone_ += n;
      bool finished = fwDone_ == fwImage_.size();
      if (finished) {
        fwOpen_ = false;
        if (fwCrc_ != fwImageCrc_) return fail(kFwErrCrc);
        fwStaged_ = true;
      }
      window[0] = finished ? 1 : 0;
      put32(1, static_cast<uint32_t>(fwDone_));
      put32(5, static_cast<uint32_t>(fwImage_.size()));
      return kStatusSuccess;
    }
    case kCommandFwInstall:
      if (!fwStaged_) return fail(kFwErrState);
      fwStaged_ = false;
      fwInstalls_++;
      fwInstalledVersion_ = fwVersion_;
      return kStatusSuccess;  // the real firmware restarts into it here
    default:  // kCommandFwCancel
      fwOpen_ = fwStaged_ = false;
      return kStatusSuccess;
  }
#else
  (void)cmd;
  (void)window;
  return kStatusNotImplemented;
#endif
}

uint8_t ExpansionMock::createSdFile(std::vector<uint8_t>& window) {
  std::string name = readLengthPrefixedString(window);
  if (name.empty()) return kStatusError;
  fs::path path = resolvePath(name);
  if (path.empty()) return kStatusError;
  openFile_.close();
  openFile_.clear();
  openFile_.open(path, std::ios::binary | std::ios::out | std::ios::trunc);
  if (!openFile_.is_open()) return kStatusError;
  fileStatus_ = kFileStatusOpenWrite;
  openFileName_ = name;
  bytesWrittenTotal_ = 0;
  return kStatusSuccess;
}

uint8_t ExpansionMock::openSdFileRead(std::vector<uint8_t>& window) {
  std::string name = readLengthPrefixedString(window);
  if (name.empty()) return kStatusError;
  fs::path path = resolvePath(name);
  if (path.empty()) return kStatusError;
  openFile_.close();
  openFile_.clear();
  openFile_.open(path, std::ios::binary | std::ios::in);
  if (!openFile_.is_open()) return kStatusError;
  fileStatus_ = kFileStatusOpenRead;
  openFileName_ = name;
  return kStatusSuccess;
}

// dataLen is a 2-byte BE count at window[0..1] (not length-prefixed-string
// style -- matches main.c's own WRITE_TO_SD_FILE exactly), data now starts
// at window[0] (the full payload, no in-band length prefix -- see
// kLengthPortOffset's own comment). The page-15 debug echo main.c used to
// have (dataLen mirrored into the 6K ROM/keyword-table shadow region) was a
// real landmine in the original and has been removed there, 2026 session --
// not mirrored here either.
uint8_t ExpansionMock::writeToSdFile(std::vector<uint8_t>& window) {
  if (auto ble = bleBackend(); ble && ble->transferOpen()) return ble->write(window);
  if (bleXfer_ != BleXfer::kNone && bleRouted_) return bleWrite(window);
  if (fileStatus_ != kFileStatusOpenWrite || !openFile_.is_open()) return kStatusError;
  if (window.size() < static_cast<size_t>(kLengthPortOffset) + 2) return kStatusError;
  uint16_t dataLen = (static_cast<uint16_t>(window[kLengthPortOffset]) << 8) |
                      window[kLengthPortOffset + 1];
  if (dataLen == 0) return kStatusError;
  if (window.size() < static_cast<size_t>(dataLen)) return kStatusError;
  openFile_.write(reinterpret_cast<const char*>(window.data()), dataLen);
  if (!openFile_.good()) return kStatusError;
  openFile_.flush();
  bytesWrittenTotal_ += dataLen;
  throttleForBytes(dataLen);
  return kStatusSuccess;
}

// requestLen capped at kMaxTransferLen (1024, was 254 pre-2026-session --
// see kLengthPortOffset's own comment for why the cap could be widened: the
// length moved out of the payload page entirely, so the payload is now the
// full window[0..kMaxTransferLen-1], not confined to one 256-byte page).
uint8_t ExpansionMock::readFromSdFile(std::vector<uint8_t>& window) {
  if (auto ble = bleBackend(); ble && ble->transferOpen()) return ble->read(window);
  if (bleXfer_ != BleXfer::kNone && bleRouted_) return bleRead(window);
  if (fileStatus_ != kFileStatusOpenRead || !openFile_.is_open()) return kStatusError;
  if (window.size() < static_cast<size_t>(kLengthPortOffset) + 2) return kStatusError;
  uint16_t requestLen = (static_cast<uint16_t>(window[kLengthPortOffset]) << 8) |
                        window[kLengthPortOffset + 1];
  if (requestLen == 0 || requestLen > kMaxTransferLen) return kStatusError;
  if (window.size() < static_cast<size_t>(requestLen)) return kStatusError;
  openFile_.read(reinterpret_cast<char*>(window.data()), requestLen);
  std::streamsize bytesRead = openFile_.gcount();
  openFile_.clear();  // clear eof/fail from a short read -- not an error here
  window[kLengthPortOffset] = static_cast<uint8_t>(bytesRead >> 8);
  window[kLengthPortOffset + 1] = static_cast<uint8_t>(bytesRead & 0xFF);
  throttleForBytes(static_cast<uint32_t>(bytesRead));
  return kStatusSuccess;
}

uint8_t ExpansionMock::closeSdFile(std::vector<uint8_t>& window) {
  if (auto ble = bleBackend(); ble && ble->transferOpen()) return ble->close();
  if (bleXfer_ != BleXfer::kNone && bleRouted_) return bleClose();
  if (!openFile_.is_open() || fileStatus_ == kFileStatusClosed) return kStatusError;
  openFile_.close();
  fileStatus_ = kFileStatusClosed;
  if (window.size() >= 4) {
    window[0] = static_cast<uint8_t>(bytesWrittenTotal_ >> 24);
    window[1] = static_cast<uint8_t>(bytesWrittenTotal_ >> 16);
    window[2] = static_cast<uint8_t>(bytesWrittenTotal_ >> 8);
    window[3] = static_cast<uint8_t>(bytesWrittenTotal_);
  }
  bytesWrittenTotal_ = 0;
  return kStatusSuccess;
}

#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
// The FL store's flash over a mock's flFlash_, as monitor.c's kFlFlash.
static fl_flash_t flStore(std::vector<uint8_t>& sectors) {
  static const fl_flash_t kFlash = {
      nullptr,
      [](void* c, uint32_t off, uint8_t* d, uint32_t n) {
        auto& f = *static_cast<std::vector<uint8_t>*>(c);
        if (off + n > f.size()) return false;
        std::copy(f.begin() + off, f.begin() + off + n, d);
        return true;
      },
      [](void* c, uint32_t off) {
        auto& f = *static_cast<std::vector<uint8_t>*>(c);
        std::fill(f.begin() + off, f.begin() + off + FL_SECTOR, 0xFF);
        return true;
      },
      [](void* c, uint32_t off, const uint8_t* d, uint32_t n) {
        auto& f = *static_cast<std::vector<uint8_t>*>(c);
        for (uint32_t i = 0; i < n; i++) f[off + i] &= d[i];  // flash: bits only clear
        return true;
      },
  };
  fl_flash_t flash = kFlash;
  flash.ctx = &sectors;
  return flash;
}
#endif

bool ExpansionMock::flFlag(const std::string& key, bool dflt) {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  fl_flash_t flash = flStore(flFlash_);
  return fl_get_flag(&flash, key.c_str(), dflt);
#else
  (void)key;
  return dflt;
#endif
}

// The GP* keywords' hardware (2026-12-09): gpio_user.c's callbacks over
// gpio_, as gpio_user_hw.c's over pico-sdk. On the dongle GP28 is taken
// under MCONF BRIDGEINT (the default) or BLDISP, and given back pulled up
// or down as its owner wants.
void ExpansionMock::gpioReset() {
  {
    std::lock_guard<std::mutex> lock(gpioMutex_);
    gpio_ = {};
  }
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  // static: the callbacks below are captureless (C function pointers)
  static const auto pin = [](void* c, uint8_t g) -> GpioPin& { return static_cast<ExpansionMock*>(c)->gpio_[g % 48]; };
  static const auto lock = [](void* c) {
    return std::unique_lock<std::mutex>(static_cast<ExpansionMock*>(c)->gpioMutex_);
  };
  gpio_user_hal_t hal = {};
  hal.ctx = this;
  hal.input = [](void* c, uint8_t g) {
    auto l = lock(c);
    GpioPin& p = pin(c, g);
    p.output = p.adc = p.pwm = false;
  };
  hal.output = [](void* c, uint8_t g, bool level) {
    auto l = lock(c);
    GpioPin& p = pin(c, g);
    p.adc = p.pwm = false;
    p.output = true;
    p.level = level;
  };
  hal.pull = [](void* c, uint8_t g, uint8_t mode) {
    auto l = lock(c);
    pin(c, g).pull = mode;
  };
  hal.read = [](void* c, uint8_t g) {
    auto l = lock(c);
    const GpioPin& p = pin(c, g);
    return p.output ? p.level : p.driven ? p.input : p.pull == 1;
  };
  hal.adc = [](void* c, uint8_t g, uint8_t) {
    auto l = lock(c);
    GpioPin& p = pin(c, g);
    p.output = p.pwm = false;
    p.adc = true;
    p.pull = 0;  // adc_gpio_init
    return p.adcValue;
  };
  hal.pwm = [](void* c, uint8_t g, uint32_t freq, uint16_t duty) {
    auto l = lock(c);
    GpioPin& p = pin(c, g);
    p.output = p.adc = false;
    p.pwm = true;
    p.pwmFreq = freq;
    p.pwmDuty = duty;
    return true;
  };
  hal.pwm_stop = [](void* c, uint8_t g, bool) {
    auto l = lock(c);
    GpioPin& p = pin(c, g);
    p.pwm = false;
    p.pwmDuty = 0;
  };
  hal.taken = [](void* c, uint8_t g) -> const char* {
    auto* m = static_cast<ExpansionMock*>(c);
    if (m->isCard() || g != 28) return nullptr;
    if (m->config_[kConfigBridgeint]) return "BRIDGEINT";
    if (m->config_[kConfigBldisp]) return "BLDISP";
    return nullptr;
  };
  hal.release = [](void* c, uint8_t g) {
    auto* m = static_cast<ExpansionMock*>(c);
    auto l = lock(c);
    GpioPin& p = pin(c, g);
    p.output = p.adc = p.pwm = false;
    p.pull = m->config_[kConfigBridgeint] ? 1 : 2;
  };
  gpio_user_init(isCard() ? GPIO_USER_BOARD_CARD : GPIO_USER_BOARD_DONGLE, &hal);
#endif
}

ExpansionMock::GpioPin ExpansionMock::gpioPin(uint8_t gpio) const {
  std::lock_guard<std::mutex> lock(gpioMutex_);
  return gpio_[gpio % 48];
}

void ExpansionMock::setGpioInput(uint8_t gpio, bool level) {
  std::lock_guard<std::mutex> lock(gpioMutex_);
  gpio_[gpio % 48].driven = true;
  gpio_[gpio % 48].input = level;
}

void ExpansionMock::setGpioAdc(uint8_t gpio, uint16_t value) {
  std::lock_guard<std::mutex> lock(gpioMutex_);
  gpio_[gpio % 48].adcValue = value;
}

void ExpansionMock::resetKeywords() {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  kw_reset();
#endif
  screenReset();
}

// ---- The Screen pane (2026-11-03): screen.c's backend, as screen_watch.c ----

void ExpansionMock::screenReset() {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  screen_backend_t b{};
  b.ctx = this;
  b.session = [](void* c) -> uint32_t {
    auto* m = static_cast<ExpansionMock*>(c);
    auto ble = m->bleBackend();
    return ble ? ble->session() : m->bleConnected_ ? m->bleLinks_ : 0;
  };
  b.display = [](void* c, const uint8_t* p, uint16_t n) -> int {
    auto* m = static_cast<ExpansionMock*>(c);
    std::vector<uint8_t> payload(p, p + n);
    auto ble = m->bleBackend();
    if (ble) return ble->display(payload);
    m->bleDisplay_.push_back(std::move(payload));
    return 1;
  };
  b.display_max = [](void* c) -> uint16_t {
    auto* m = static_cast<ExpansionMock*>(c);
    auto ble = m->bleBackend();
    return static_cast<uint16_t>(std::min<size_t>(ble ? ble->displayMax() : m->bleDisplayMax_, 256));
  };
  b.enabled = [](void* c) { return static_cast<ExpansionMock*>(c)->config_[kConfigBldisp] != 0; };
  b.now_us = [](void* c) {
    return static_cast<uint32_t>(static_cast<double>(static_cast<ExpansionMock*>(c)->emulatedCycles_) * 1e6 / kCpuHz);
  };
  b.rom_byte = [](void* c, uint16_t addr) -> int {  // romImage_ starts at 8800H
    auto* m = static_cast<ExpansionMock*>(c);
    if (addr < 0x8800 || static_cast<size_t>(addr - 0x8800) >= m->romImage_.size()) return -1;
    return m->romImage_[addr - 0x8800];
  };
  b.lock = [](void* c) { static_cast<ExpansionMock*>(c)->screenMutex_.lock(); };
  b.unlock = [](void* c) { static_cast<ExpansionMock*>(c)->screenMutex_.unlock(); };
  screen_init(&b);
#endif
}

bool ExpansionMock::helpTerminal() const {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  return help_terminal();
#else
  return false;
#endif
}

void ExpansionMock::helpPoll(std::vector<uint8_t>& window, uint32_t nowMs) {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  help_poll(window.data(), nowMs);
#else
  (void)window;
  (void)nowMs;
#endif
}

void ExpansionMock::screenPoll() {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  std::unique_lock<std::mutex> one(screenPollMutex_, std::try_to_lock);
  if (!one.owns_lock()) return;  // the other thread is sending: it takes this too
  for (int i = 0; i < 64 && screen_poll(); i++) {
  }
#endif
}

void ExpansionMock::screenWrite(uint16_t addr, uint8_t value) {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  if (!windowServed()) return;  // asleep: the PIO stopped with the clocks
  static const bool log = std::getenv("SCREENLOG") != nullptr;  // BASIC's buffers' writes, timed in ms
  if (log && (addr >= 0x7B60 || (addr >= 0x787E && addr <= 0x7880)))
    std::fprintf(stderr, "W %04X %02X @%llu\n", addr, value, static_cast<unsigned long long>(emulatedCycles_ / 1300));
  screen_watch_write(addr, value);
#else
  (void)addr;
  (void)value;
#endif
}

// ---- Wi-Fi (2026-10-06) ----
//
// Fake networks in place of the CYW43 (RP2350/wifi_link.c): the same
// window layouts and EXP_WIFI_ERR_* codes as the firmware's commands.

namespace {
std::string upperText(std::string s) {
  for (char& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  return s;
}
}  // namespace

const std::string* ExpansionMock::wifiRemembered(const std::string& ssid) const {
  for (const auto& known : wifiKnown_)
    if (known.first == ssid) return &known.second;
  return nullptr;
}

// Joins `net` (nullptr: not in range) with `password`; remembers it.
uint8_t ExpansionMock::wifiJoin(const WifiNetwork* net, const std::string& ssid, const std::string& password,
                                std::vector<uint8_t>& window) {
  auto fail = [&](uint8_t code) {
    wifiSsid_.clear();
    window[0] = code;
    return kStatusError;
  };
  if (!net) return fail(kWifiErrNotFound);
  if (net->security != "OPEN" && password != net->password) return fail(kWifiErrBadPassword);
  wifiSsid_ = ssid;
  for (auto it = wifiKnown_.begin(); it != wifiKnown_.end(); ++it)
    if (it->first == ssid) {
      wifiKnown_.erase(it);
      break;
    }
  wifiKnown_.insert(wifiKnown_.begin(), {ssid, password});
  if (wifiKnown_.size() > static_cast<size_t>(kWifiRemembered)) wifiKnown_.pop_back();
  std::string ip = kWifiIp;
  window[0] = static_cast<uint8_t>(ip.size());
  std::copy(ip.begin(), ip.end(), window.begin() + 1);
  return kStatusSuccess;
}

uint8_t ExpansionMock::wifiCommand(uint8_t cmd, std::vector<uint8_t>& window) {
  auto scan = [&] {
    wifiFound_ = wifiNetworks_;
    std::stable_sort(wifiFound_.begin(), wifiFound_.end(),
                     [](const WifiNetwork& a, const WifiNetwork& b) { return a.rssi > b.rssi; });
  };
  auto find = [&](const std::string& ssid) -> const WifiNetwork* {
    for (const auto& net : wifiFound_)
      if (net.ssid == ssid) return &net;
    for (const auto& net : wifiFound_)
      if (upperText(net.ssid) == upperText(ssid)) return &net;
    return nullptr;
  };
  // The password to use (pc_exp.h): given, else remembered, else none for
  // an open network; false if a secured one has none.
  auto password = [&](size_t at, const std::string& ssid, const WifiNetwork* net, std::string& out) {
    if (window[at] != kWifiPwNone) {
      out.assign(window.begin() + static_cast<long>(at + 1),
                 window.begin() + static_cast<long>(at + 1 + std::min<size_t>(window[at], kWifiPwMax)));
      return true;
    }
    if (const std::string* known = wifiRemembered(ssid)) {
      out = *known;
      return true;
    }
    out.clear();
    return !net || net->security == "OPEN";
  };
  auto fail = [&](uint8_t code) {
    window[0] = code;
    return kStatusError;
  };
  switch (cmd) {
    case kCommandWifiScan: {
      scan();
      size_t count = wifiFound_.size();
      for (size_t i = 0; i < count; i++) {
        const WifiNetwork& net = wifiFound_[i];
        size_t at = 2 + i * kDirRecordSize;
        writeText(net.ssid, window, at, kDirNameLen);
        writeText(std::to_string(net.rssi) + " " + net.security + (wifiRemembered(net.ssid) ? "*" : ""), window,
                  at + kDirNameLen, kDirSizeTextLen);
        std::fill(window.begin() + static_cast<long>(at + kDirNameLen + kDirSizeTextLen),
                  window.begin() + static_cast<long>(at + kDirRecordSize), 0);
      }
      window[0] = 0;
      window[1] = static_cast<uint8_t>(count);
      writeText(std::to_string(count) + " FOUND", window, 2 + count * kDirRecordSize, kSummaryLineLen);
      return kStatusSuccess;
    }
    case kCommandWifiConnect: {
      if (window[0] >= wifiFound_.size()) return fail(kWifiErrNotFound);
      WifiNetwork net = wifiFound_[window[0]];
      std::string pw;
      if (net.security == "WEP") return fail(kWifiErrWep);
      if (!password(1, net.ssid, &net, pw)) return fail(kWifiErrNeedPassword);
      return wifiJoin(&net, net.ssid, pw, window);
    }
    case kCommandWifiConnectName: {
      size_t len = std::min<size_t>(window[0], kWifiSsidMax);
      std::string ssid(window.begin() + 1, window.begin() + 1 + static_cast<long>(len));
      if (len == 0 && !wifiSsid_.empty()) {  // already on one
        std::string ip = kWifiIp;
        window[0] = static_cast<uint8_t>(ip.size());
        std::copy(ip.begin(), ip.end(), window.begin() + 1);
        return kStatusSuccess;
      }
      scan();
      if (len == 0) {
        for (const auto& net : wifiFound_)
          if (const std::string* known = wifiRemembered(net.ssid)) {
            WifiNetwork copy = net;
            std::string pw = *known;  // a copy: wifiJoin() re-files the entry `known` points into
            return wifiJoin(&copy, copy.ssid, pw, window);
          }
        return fail(kWifiErrNoneKnown);
      }
      const WifiNetwork* net = find(ssid);
      WifiNetwork copy;
      if (net) {
        copy = *net;
        ssid = copy.ssid;
        if (copy.security == "WEP") return fail(kWifiErrWep);
      }
      std::string pw;
      if (!password(1 + kWifiSsidMax, ssid, net ? &copy : nullptr, pw)) return fail(kWifiErrNeedPassword);
      return wifiJoin(net ? &copy : nullptr, ssid, pw, window);
    }
    case kCommandWifiDisconnect:
      wifiSsid_.clear();
      return kStatusSuccess;
    case kCommandWifiStatus: {
      std::string ip = wifiSsid_.empty() ? "" : kWifiIp;
      window[0] = wifiSsid_.empty() ? 0 : 2;
      window[1] = static_cast<uint8_t>(wifiSsid_.size());
      std::copy(wifiSsid_.begin(), wifiSsid_.end(), window.begin() + 2);
      window[2 + wifiSsid_.size()] = static_cast<uint8_t>(ip.size());
      std::copy(ip.begin(), ip.end(), window.begin() + 3 + static_cast<long>(wifiSsid_.size()));
      return kStatusSuccess;
    }
    case kCommandWifiConfig: {  // the firmware's lines (wifi_link.c config_listing())
      if (wifiSsid_.empty()) {
        window[0] = 0;
        return kStatusError;
      }
      auto line = [](const std::string& label, const std::string& value) {
        std::string text = label;
        text.resize(12, ' ');
        return text + " " + value;
      };
      const std::string lines[] = {line("IP ADDRESS", kWifiIp),      line("SUBNET MASK", "255.255.255.0"),
                                   line("GATEWAY", "192.168.1.1"),  line("DNS SERVER", "192.168.1.1"),
                                   line("ACCESS POINT", wifiSsid_), line("MAC", "28:CD:C1:00:15:00")};
      size_t count = 0;
      for (const std::string& text : lines) {
        size_t at = 2 + count * kDirRecordSize;
        std::fill(window.begin() + static_cast<long>(at), window.begin() + static_cast<long>(at + kDirRecordSize), 0);
        writeText(text, window, at, kDirNameLen + kDirSizeTextLen);
        count++;
      }
      window[0] = 0;
      window[1] = static_cast<uint8_t>(count);
      writeText("HOSTNAME " + hostName(), window, 2 + count * kDirRecordSize, kSummaryLineLen);
      return kStatusSuccess;
    }
    case kCommandWifiForget: {
      std::string ssid(window.begin() + 1, window.begin() + 1 + std::min<long>(window[0], kWifiSsidMax));
      size_t before = wifiKnown_.size();
      wifiKnown_.erase(std::remove_if(wifiKnown_.begin(), wifiKnown_.end(),
                                      [&](const auto& known) {
                                        return ssid.empty() || upperText(known.first) == upperText(ssid);
                                      }),
                       wifiKnown_.end());
      window[0] = static_cast<uint8_t>(before - wifiKnown_.size());
      return kStatusSuccess;
    }
    default:
      return kStatusNotImplemented;
  }
}

// ---- BLE (2026-09-27) ----
//
// A fake peer in place of the firmware's radio (RP2350/pc_exp.h's
// EXP_COMMAND_BLE_*): what the keywords see is the same, a SUCCESS/ERROR
// per command with the same window layouts. BLE_PROTOCOL.md's error codes
// come back at window[0]: 3 = not found, 4 = exists, 0 = no link.

namespace {
std::string bleNameFromSlot(const std::vector<uint8_t>& window) {
  size_t len = (static_cast<size_t>(window[0]) << 8) | window[1];
  if (len > 40) len = 40;
  return std::string(window.begin() + 2, window.begin() + 2 + static_cast<long>(len));
}

std::string upper(std::string s) {
  for (char& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  return s;
}
}  // namespace

std::string ExpansionMock::bleCwd() const { return pc1500::ble::joinHostPath(bleCwdNames_); }

// The fake server's folders (2026-11-13), as BLE_PROTOCOL.md's DIR and FS
// say and the host app does them: DIR's answer comes back as it would off
// the link, [len hi][len lo] then the ACK's payload.
uint8_t ExpansionMock::bleFolders(uint8_t cmd, std::vector<uint8_t>& window) {
  namespace b = pc1500::ble;
  auto fail = [&](uint8_t code) {
    window[0] = code;
    return kStatusError;
  };
  auto parentOf = [](const std::string& path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
  };
  auto leafOf = [](const std::string& path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
  };
  auto isDir = [&](const std::string& path) { return path.empty() || bleDirs_.count(path) > 0; };
  auto lower = [](std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
  };
  if (!bleCwdNames_.empty() && !isDir(b::joinHostPath(bleCwdNames_))) bleCwdNames_.clear();  // gone: the root
  std::vector<std::string> names;
  if (cmd == kCommandBleDir) {
    size_t start = static_cast<size_t>(window[kBleFileArgs]) << 8 | window[kBleFileArgs + 1];
    if (!b::resolveHostPath(bleCwdNames_, bleNameFromSlot(window), &names)) return fail(3);
    std::string dir = b::joinHostPath(names);
    if (!isDir(dir)) return fail(3);
    std::vector<std::pair<bool, std::string>> all;  // (file, path)
    for (const std::string& d : bleDirs_)
      if (parentOf(d) == dir) all.push_back({false, d});
    for (const auto& f : bleFiles_)
      if (parentOf(f.first) == dir) all.push_back({true, f.first});
    std::sort(all.begin(), all.end(), [&](const auto& x, const auto& y) {
      if (x.first != y.first) return !x.first;
      return lower(leafOf(x.second)) < lower(leafOf(y.second));
    });
    std::vector<uint8_t> p{static_cast<uint8_t>(all.size()), static_cast<uint8_t>(all.size() >> 8), 0};
    uint8_t count = 0;
    for (size_t i = start; i < all.size() && count < 255; i++) {
      std::string leaf = leafOf(all[i].second);
      if (p.size() + 6 + leaf.size() > kBleDirRoom) break;
      uint32_t size = all[i].first ? static_cast<uint32_t>(bleFiles_[all[i].second].size()) : 0;
      p.push_back(all[i].first ? 0 : 1);
      for (int k = 0; k < 4; k++) p.push_back(static_cast<uint8_t>(size >> (8 * k)));
      p.push_back(static_cast<uint8_t>(leaf.size()));
      p.insert(p.end(), leaf.begin(), leaf.end());
      count++;
    }
    p[2] = count;
    window[0] = static_cast<uint8_t>(p.size() >> 8);
    window[1] = static_cast<uint8_t>(p.size());
    std::copy(p.begin(), p.end(), window.begin() + 2);
    return kStatusSuccess;
  }
  uint8_t op = window[kBleFsArgs];
  bool overwrite = window[kBleFsArgs + 1] & 0x01;
  std::vector<uint8_t> second(window.begin() + 42, window.begin() + 84);
  std::string name = bleNameFromSlot(window), name2 = bleNameFromSlot(second);
  bool okName = b::resolveHostPath(bleCwdNames_, name, &names);
  std::string path = b::joinHostPath(names);
  switch (op) {
    case b::kFsPwd: {
      std::string cwd = "/" + b::joinHostPath(bleCwdNames_);
      window[0] = static_cast<uint8_t>(cwd.size());
      std::copy(cwd.begin(), cwd.end(), window.begin() + 1);
      return kStatusSuccess;
    }
    case b::kFsCd:
      if (!okName || !isDir(path)) return fail(3);
      bleCwdNames_ = names;
      return kStatusSuccess;
    case b::kFsMkdir:
      if (!okName) return fail(5);
      if (names.empty() || bleDirs_.count(path) || bleFiles_.count(path)) return fail(4);
      if (!isDir(parentOf(path))) return fail(3);
      bleDirs_.insert(path);
      return kStatusSuccess;
    case b::kFsRmdir:
      if (!okName || names.empty() || !bleDirs_.count(path)) return fail(3);
      for (const std::string& d : bleDirs_)
        if (parentOf(d) == path) return fail(5);
      for (const auto& f : bleFiles_)
        if (parentOf(f.first) == path) return fail(5);
      bleDirs_.erase(path);
      return kStatusSuccess;
    case b::kFsRm:
      if (!okName || !bleFiles_.count(path)) return fail(3);
      bleFiles_.erase(path);
      return kStatusSuccess;
    case b::kFsCp:
    case b::kFsMv: {
      if (!okName) return fail(5);
      bool fromDir = !names.empty() && bleDirs_.count(path) > 0;
      if (names.empty() || (!bleFiles_.count(path) && !(op == b::kFsMv && fromDir))) return fail(3);
      std::vector<std::string> to;
      if (!b::resolveHostPath(bleCwdNames_, name2, &to)) return fail(5);
      if (isDir(b::joinHostPath(to))) to.push_back(names.back());  // into it
      std::string dest = b::joinHostPath(to);
      if (to.empty() || dest == path || bleDirs_.count(dest)) return fail(4);
      if (fromDir && dest.rfind(path + "/", 0) == 0) return fail(5);  // into itself
      if (bleFiles_.count(dest) && !overwrite) return fail(4);
      if (!isDir(parentOf(dest))) return fail(3);
      if (!fromDir) {
        std::vector<uint8_t> data = bleFiles_[path];
        bleFiles_[dest] = data;
        if (op == b::kFsMv) bleFiles_.erase(path);
        return kStatusSuccess;
      }
      std::set<std::string> dirs;  // a directory moved: everything under it too
      for (const std::string& d : bleDirs_)
        dirs.insert(d == path || d.rfind(path + "/", 0) == 0 ? dest + d.substr(path.size()) : d);
      std::map<std::string, std::vector<uint8_t>> files;
      for (auto& f : bleFiles_)
        files[f.first.rfind(path + "/", 0) == 0 ? dest + f.first.substr(path.size()) : f.first] = std::move(f.second);
      bleDirs_ = std::move(dirs);
      bleFiles_ = std::move(files);
      return kStatusSuccess;
    }
    default:
      return fail(2);
  }
}

void ExpansionMock::setBlePeerPaired(const std::string& name, bool paired) {
  if (paired) bleUnpaired_.erase(upper(name));
  else bleUnpaired_.insert(upper(name));
}

bool ExpansionMock::blePeerPaired(const std::string& name) const { return !bleUnpaired_.count(upper(name)); }

// The link drops once bleDropAfter_ more file bytes have moved.
bool ExpansionMock::bleMoved(size_t bytes) {
  if (bleDropAfter_ < 0) return true;
  bleDropAfter_ -= static_cast<long>(bytes);
  if (bleDropAfter_ >= 0) return true;
  bleConnected_ = false;
  bleXferFailed_ = true;
  bleDropAfter_ = -1;
  return false;
}

uint8_t ExpansionMock::bleCommand(uint8_t cmd, std::vector<uint8_t>& window) {
  if (auto ble = bleBackend()) return ble->command(cmd, window);  // a real link
  auto connected = [&](const std::string& name) {
    bleConnected_ = true;
    bleLinks_++;
    bleLastHost_ = name;
    bleLinkedName_ = name;
    bleInbox_.clear();  // a new link empties the inbox (BLE_PROTOCOL.md)
    bleAdvertising_ = false;
    window[0] = static_cast<uint8_t>(name.size());
    std::copy(name.begin(), name.end(), window.begin() + 1);
    return kStatusSuccess;
  };
  auto fail = [&](uint8_t code) {
    window[0] = code;
    return kStatusError;
  };
  switch (cmd) {
    case kCommandBleScan: {
      uint16_t count = 0;
      for (const std::string& name : blePeers_) {
        size_t at = 2 + static_cast<size_t>(count) * kDirRecordSize;
        writeText(name, window, at, kDirNameLen);
        writeText("", window, at + kDirNameLen, kDirSizeTextLen);
        std::fill(window.begin() + static_cast<long>(at + kDirNameLen + kDirSizeTextLen),
                  window.begin() + static_cast<long>(at + kDirRecordSize), 0);
        count++;
      }
      window[0] = static_cast<uint8_t>(count >> 8);
      window[1] = static_cast<uint8_t>(count);
      writeText(std::to_string(count) + " FOUND", window, 2 + static_cast<size_t>(count) * kDirRecordSize,
                kSummaryLineLen);
      return kStatusSuccess;
    }
    case kCommandBleConnect:
      if (window[0] >= blePeers_.size()) return fail(0);
      if (!blePeerPaired(blePeers_[window[0]])) return fail(8);  // ERR NOT_PAIRED
      return connected(blePeers_[window[0]]);
    case kCommandBleConnectName: {
      std::string wanted = upper(bleNameFromSlot(window));
      if (wanted.empty()) wanted = upper(bleLastHost_);  // BLCON with no name
      if (wanted.empty()) return fail(0);
      for (const std::string& name : blePeers_)
        if (upper(name) == wanted) return blePeerPaired(name) ? connected(name) : fail(8);
      return fail(0);
    }

    // ---- pairing (2026-10-03): the fake peer's user checks the code ----
    case kCommandBlePairBegin: {  // in: [0][index] or [1][len][name]; out: [6 digits][len][name]
      std::string found;
      if (window[0] == 0) {
        if (window[1] < blePeers_.size()) found = blePeers_[window[1]];
      } else {
        std::string wanted = upper(std::string(window.begin() + 2, window.begin() + 2 + window[1]));
        for (const std::string& name : blePeers_)
          if (upper(name) == wanted) found = name;
      }
      if (found.empty()) return fail(0);
      bleConnected_ = false;
      blePairing_ = found;
      std::copy(kBlePairCode, kBlePairCode + 6, window.begin());
      window[6] = static_cast<uint8_t>(found.size());
      std::copy(found.begin(), found.end(), window.begin() + 7);
      return kStatusSuccess;
    }
    case kCommandBlePairConfirm: {  // in: [ok]; out: [0 wait | 1 paired + len + name | 2 refused]
      if (blePairing_.empty()) return fail(0);
      if (window[0] && blePairAfter_ > 0) {
        blePairAfter_--;
        window[0] = 0;
        return kStatusSuccess;
      }
      std::string name = blePairing_;
      blePairing_.clear();
      if (!window[0] || !blePairAccept_) {
        window[0] = 2;
        return kStatusSuccess;
      }
      setBlePeerPaired(name, true);
      connected(name);
      std::copy_backward(window.begin(), window.begin() + 1 + window[0], window.begin() + 2 + window[0]);
      window[0] = 1;
      return kStatusSuccess;
    }
    case kCommandBlePairAnswer:
      if (blePairFrom_.empty()) return kStatusSuccess;
      blePairAnswered_ = window[0] ? 1 : 0;
      if (window[0]) {
        setBlePeerPaired(blePairFrom_, true);
        bleConnectAfter_ = 0;  // it connects at the next check
        bleConnectName_ = blePairFrom_;
      }
      blePairFrom_.clear();
      return kStatusSuccess;
    case kCommandBleUnpair: {  // in: [len][name], 0 = all; out: how many
      std::string wanted = upper(std::string(window.begin() + 1, window.begin() + 1 + window[0]));
      uint8_t count = 0;
      for (const std::string& name : blePeers_)
        if (blePeerPaired(name) && (wanted.empty() || upper(name) == wanted)) {
          setBlePeerPaired(name, false);
          count++;
        }
      window[0] = count;
      return kStatusSuccess;
    }
    case kCommandBleDisconnect:
      bleConnected_ = false;
      bleAdvertising_ = false;
      bleOfferOut_ = bleOfferIn_ = false;
      bleXfer_ = BleXfer::kNone;
      return kStatusSuccess;
    case kCommandBleText: {
      if (!bleConnected_) return fail(0);
      size_t len = (static_cast<size_t>(window[0]) << 8) | window[1];
      bleText_.append(window.begin() + 2, window.begin() + 2 + static_cast<long>(len));
      return kStatusSuccess;
    }
    case kCommandBleFilePut: {
      if (!bleConnected_) return fail(0);
      std::vector<std::string> names;
      if (!pc1500::ble::resolveHostPath(bleCwdNames_, bleNameFromSlot(window), &names) || names.empty())
        return fail(5);
      std::string name = pc1500::ble::joinHostPath(names);
      names.pop_back();
      if (bleDirs_.count(name) || (!names.empty() && !bleDirs_.count(pc1500::ble::joinHostPath(names))))
        return fail(5);  // a directory, or no such parent
      bool overwrite = window[kBleFileArgs + 1] & 0x01;
      if (bleFiles_.count(name) && !overwrite) return fail(4);
      bleXfer_ = BleXfer::kPut;
      bleXferName_ = name;
      bleXferData_.clear();
      bleXferFailed_ = false;
      bleRouted_ = true;
      bleXferP2p_ = false;
      return kStatusSuccess;
    }
    case kCommandBleFileGet: {
      if (!bleConnected_) return fail(0);
      std::vector<std::string> names;
      if (!pc1500::ble::resolveHostPath(bleCwdNames_, bleNameFromSlot(window), &names)) return fail(3);
      auto it = bleFiles_.find(pc1500::ble::joinHostPath(names));
      if (it == bleFiles_.end()) return fail(3);
      bleXfer_ = BleXfer::kGet;
      bleXferData_ = it->second;
      bleXferPos_ = 0;
      bleXferFailed_ = false;
      bleRouted_ = window[kBleFileArgs] != 0;  // unrouted: BLGET "name" onto the card
      // its kind, unless a test wants an old server's "unknown"
      window[0] = bleKindUnknown_ ? 0xFF : pc1500::ble::fileKind(it->second);
      for (int i = 0; i < 4; i++)  // its size, big end first (BLGET's progress)
        window[kBleFileArgs + 2 + i] = static_cast<uint8_t>(it->second.size() >> (24 - 8 * i));
      return kStatusSuccess;
    }

    // ---- peer-to-peer (2026-09-28): the peer plays another PC-1500 ----
    case kCommandBleAdvertise:
      bleAdvertising_ = window[0] != 0 && !bleConnected_;
      return kStatusSuccess;
    case kCommandBleStatus: {
      // Each check is a POLL of the waiting keyword: the peer's countdowns.
      if (bleAdvertising_ && bleConnectAfter_ >= 0 && bleConnectAfter_-- == 0) {
        bleConnected_ = true;
        bleLinks_++;
        bleLinkedName_ = bleConnectName_;
        bleAdvertising_ = false;
        bleInbox_.clear();
      }
      if (bleOfferOut_ && !bleAnswered_ && bleAnswerAfter_ >= 0 && bleAnswerAfter_-- == 0) {
        bleAnswered_ = true;
        bleAccepted_ = bleAnswerAccept_;
      }
      uint8_t flags = 0;
      if (bleConnected_) flags |= kBleStatusLinked;
      if (bleConnected_ && blePeerIsServer_) flags |= kBleStatusServer;
      if (bleAdvertising_) flags |= kBleStatusAdvertising;
      if (bleOfferIn_ && bleConnected_) flags |= kBleStatusOfferIn;
      if (bleOfferOut_ && bleAnswered_) flags |= kBleStatusAnswered | (bleAccepted_ ? kBleStatusAccepted : 0);
      if (bleAdvertising_ && !blePairFrom_.empty()) {
        flags |= kBleStatusPairAsk;
        std::copy(kBlePairCode, kBlePairCode + 6, window.begin() + kBleFileArgs);
      }
      window[0] = flags;
      window[1] = static_cast<uint8_t>(bleLinkedName_.size());
      std::copy(bleLinkedName_.begin(), bleLinkedName_.end(), window.begin() + 2);
      return kStatusSuccess;
    }
    case kCommandBleOffer: {
      if (!bleConnected_) return fail(0);
      const uint8_t* a = &window[kBleFileArgs];
      bleReceived_ = BleOffer{a[0], static_cast<uint32_t>(a[2] << 24 | a[3] << 16 | a[4] << 8 | a[5]),
                              bleNameFromSlot(window), {}};
      bleOfferOut_ = true;
      bleAnswered_ = bleAccepted_ = false;
      bleWithdrawn_ = false;
      return kStatusSuccess;
    }
    case kCommandBleWithdraw:
      if (bleOfferOut_) bleWithdrawn_ = true;
      bleOfferOut_ = bleAnswered_ = false;
      return kStatusSuccess;
    case kCommandBleOfferGet: {
      if (!bleOfferIn_) return kStatusError;
      const BleOffer& o = bleOfferInFile_;
      window[0] = 0;
      window[1] = static_cast<uint8_t>(o.name.size());
      std::copy(o.name.begin(), o.name.end(), window.begin() + 2);
      uint8_t* a = &window[kBleFileArgs];
      a[0] = o.kind;
      a[1] = 0;
      for (int i = 0; i < 4; i++) a[2 + i] = static_cast<uint8_t>(o.size >> (24 - 8 * i));
      return kStatusSuccess;
    }
    case kCommandBleAnswer:
      if (!bleOfferIn_ || !bleConnected_) return fail(0);
      bleOfferIn_ = false;
      if (!window[0]) {
        bleRefused_ = true;
        return kStatusSuccess;
      }
      bleXfer_ = BleXfer::kGet;
      bleXferData_ = bleOfferInFile_.data;
      bleXferPos_ = 0;
      bleXferFailed_ = false;
      bleRouted_ = window[1] != 0;
      return kStatusSuccess;
    case kCommandBleSend:
      if (!bleOfferOut_ || !bleAnswered_ || !bleAccepted_ || !bleConnected_) return kStatusError;
      bleOfferOut_ = bleAnswered_ = false;
      bleXfer_ = BleXfer::kPut;
      bleXferData_.clear();
      bleXferFailed_ = false;
      bleXferP2p_ = true;
      bleRouted_ = window[0] != 0;
      return kStatusSuccess;
    case kCommandBleDataWrite:
      return bleWrite(window);
    case kCommandBleDataRead:
      return bleRead(window);
    case kCommandBleDataClose:
      if (window[0]) bleXferFailed_ = true;  // abandoned
      return bleClose();

    // ---- peer messaging (2026-09-29) ----
    case kCommandBleMsgSend: {
      if (!bleConnected_) return fail(0);
      if (bleBusyFor_ > 0) {
        bleBusyFor_--;
        return fail(6);  // ERR BUSY: its inbox is full
      }
      size_t len = (static_cast<size_t>(window[0]) << 8) | window[1];
      bleSent_.emplace_back(window.begin() + 2, window.begin() + 2 + static_cast<long>(len));
      return kStatusSuccess;
    }
    case kCommandBleMsgWait: {
      uint16_t s = static_cast<uint16_t>(window[0] << 8 | window[1]);
      bleRecvHasDeadline_ = s != 0xFFFF;
      bleRecvDeadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(s);
      return kStatusSuccess;
    }
    case kCommandBleMsgRecv: {
      bleDeliver();
      if (bleInbox_.empty()) {
        if (bleRecvHasDeadline_ && std::chrono::steady_clock::now() >= bleRecvDeadline_) window[0] = 1;
        else window[0] = bleConnected_ ? 0 : 2;
        return kStatusError;
      }
      const std::vector<uint8_t>& m = bleInbox_.front();
      window[0] = static_cast<uint8_t>(m.size() >> 8);
      window[1] = static_cast<uint8_t>(m.size());
      std::copy(m.begin(), m.end(), window.begin() + 2);
      bleInbox_.pop_front();
      return kStatusSuccess;
    }
    case kCommandBleDir:
    case kCommandBleFs:
      if (!bleConnected_) return fail(0);
      return bleFolders(cmd, window);
    case kCommandBlePaper:  // PAPER (BLE_PROTOCOL.md "Paper")
      if (!bleConnected_) return fail(0);
      if (!blePeerPrints_ || window[0] < 1 || window[0] > 3) return fail(2);  // ERR UNSUPPORTED
      blePaperOps_.push_back(window[0]);
      if (window[0] == 3) blePaper_.clear();
      return kStatusSuccess;
    case kCommandBleDisplayClear:  // a DISPLAY CLEAR record to the peer
      if (!bleConnected_) return fail(0);
      bleScreenClears_++;
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
      screen_clear();
#endif
      return kStatusSuccess;
    case kCommandBleMsgCount:
      bleDeliver();
      window[0] = static_cast<uint8_t>(bleInbox_.size());
      window[1] = bleConnected_ ? 1 : 0;
      return kStatusSuccess;
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
    case kCommandBlePlot: {  // as frames, each drawn as the app would
      if (!bleConnected_) return fail(0);
      if (!blePeerPlots_) return fail(2);  // ERR UNSUPPORTED
      uint16_t len = static_cast<uint16_t>((window[0] << 8) | window[1]);
      const uint8_t* payload = &window[2];
      uint8_t frame[220];  // the firmware's at a 247-byte MTU: 244, less the seal's 20 and the header
      plot_split_t split;
      plot_split_start(&split, payload, len);
      while (uint16_t n = plot_split_next(&split, payload, len, frame, sizeof frame)) {
        if (!blePaper_.addPayload(frame, n)) return fail(1);  // ERR BAD_FRAME
        blePlotFrames_++;
      }
      return kStatusSuccess;
    }
#endif
    default:
      return kStatusNotImplemented;
  }
}

// Messages in transit arrive after their polls; the inbox holds 8.
void ExpansionMock::bleDeliver() {
  for (auto& m : bleIncoming_)
    if (m.first > 0) m.first--;
  while (!bleIncoming_.empty() && bleIncoming_.front().first == 0 && bleInbox_.size() < 8) {
    bleInbox_.push_back(std::move(bleIncoming_.front().second));
    bleIncoming_.pop_front();
  }
}

uint8_t ExpansionMock::bleWrite(std::vector<uint8_t>& window) {
  uint16_t len = static_cast<uint16_t>((window[kLengthPortOffset] << 8) | window[kLengthPortOffset + 1]);
  if (bleXfer_ != BleXfer::kPut || bleXferFailed_ || !bleMoved(len)) return kStatusError;
  bleXferData_.insert(bleXferData_.end(), window.begin(), window.begin() + len);
  return kStatusSuccess;
}

uint8_t ExpansionMock::bleRead(std::vector<uint8_t>& window) {
  uint16_t want = static_cast<uint16_t>((window[kLengthPortOffset] << 8) | window[kLengthPortOffset + 1]);
  if (bleXfer_ != BleXfer::kGet || bleXferFailed_) return kStatusError;
  size_t n = std::min<size_t>(want, bleXferData_.size() - bleXferPos_);
  if (!bleMoved(n)) return kStatusError;
  std::copy(bleXferData_.begin() + static_cast<long>(bleXferPos_),
            bleXferData_.begin() + static_cast<long>(bleXferPos_ + n), window.begin());
  bleXferPos_ += n;
  window[kLengthPortOffset] = static_cast<uint8_t>(n >> 8);
  window[kLengthPortOffset + 1] = static_cast<uint8_t>(n);
  return kStatusSuccess;
}

// SUCCESS only if the whole file moved: a failed save leaves nothing behind.
uint8_t ExpansionMock::bleClose() {
  bool ok = !bleXferFailed_ && bleXfer_ != BleXfer::kNone;
  if (bleXfer_ == BleXfer::kPut && ok && bleXferP2p_) bleReceived_.data = bleXferData_;  // BLPUT's
  else if (bleXfer_ == BleXfer::kPut && ok) bleFiles_[bleXferName_] = bleXferData_;
  bleXferP2p_ = false;
  if (bleXfer_ == BleXfer::kGet && bleXferPos_ != bleXferData_.size()) ok = false;
  bleXfer_ = BleXfer::kNone;
  return ok ? kStatusSuccess : kStatusError;
}

uint8_t ExpansionMock::getSdFileSize(std::vector<uint8_t>& window) {
  if (fileStatus_ == kFileStatusClosed || openFileName_.empty()) return kStatusError;
  fs::path path = resolvePath(openFileName_);
  if (path.empty()) return kStatusError;
  std::error_code ec;
  uint64_t size = fs::file_size(path, ec);
  if (ec || window.size() < 4) return kStatusError;
  window[0] = static_cast<uint8_t>(size >> 24);
  window[1] = static_cast<uint8_t>(size >> 16);
  window[2] = static_cast<uint8_t>(size >> 8);
  window[3] = static_cast<uint8_t>(size);
  return kStatusSuccess;
}

uint8_t ExpansionMock::getSdFileStatus(std::vector<uint8_t>& window) {
  if (window.empty()) return kStatusError;
  window[0] = fileStatus_;
  return kStatusSuccess;
}

uint8_t ExpansionMock::getSdFileName(std::vector<uint8_t>& window) {
  if (fileStatus_ == kFileStatusClosed || openFileName_.empty()) return kStatusError;
  writeLengthPrefixedString(openFileName_, window, kScratchOffset);
  return kStatusSuccess;
}

uint8_t ExpansionMock::removeSdFile(std::vector<uint8_t>& window) {
  std::string name = readLengthPrefixedString(window);
  if (name.empty()) return kStatusError;
  fs::path path = resolvePath(name);
  if (path.empty()) return kStatusError;
  std::error_code ec;
  // SDRM (rom.asm) must only ever delete a file, never a directory --
  // SDRMDIR is the only sanctioned way to remove one. Without this,
  // fs::remove below would happily remove an *empty* directory too.
  if (!fs::is_regular_file(path, ec) || ec) return kStatusError;
  bool removed = fs::remove(path, ec);
  return (removed && !ec) ? kStatusSuccess : kStatusError;
}

// No real host equivalent of an SD volume label -- returns a fixed mock
// label (the configured root directory's own folder name) regardless of
// the requested volume name, matching this being a mock, not real FS_*
// volume-label lookup logic.
uint8_t ExpansionMock::readSdVolumeLabel(std::vector<uint8_t>& window) {
  std::string requestedVolume = readLengthPrefixedString(window);
  if (requestedVolume.empty() || rootDir_.empty()) return kStatusError;
  std::string label = rootDir_.filename().string();
  if (label.empty()) label = "MOCKSD";
  writeLengthPrefixedString(label, window, kScratchOffset);
  return kStatusSuccess;
}

// Deletes every regular file directly inside rootDir_ -- destructive by
// design, mirroring the real FORMAT command's own intent. Does not touch
// subdirectories. Callers should not point rootDir_ at anything they care
// about (see README.md's own warning).
uint8_t ExpansionMock::formatSdCard(std::vector<uint8_t>& window) {
  std::string requestedVolume = readLengthPrefixedString(window);
  if (requestedVolume.empty() || rootDir_.empty()) return kStatusError;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(rootDir_, ec)) {
    if (entry.is_regular_file()) {
      std::error_code removeEc;
      fs::remove(entry.path(), removeEc);
    }
  }
  return ec ? kStatusError : kStatusSuccess;
}

uint8_t ExpansionMock::changeSdDir(std::vector<uint8_t>& window) {
  std::string name = readLengthPrefixedString(window);
  if (name.empty()) return kStatusError;
  fs::path target = resolvePath(name);
  if (target.empty()) return kStatusError;
  std::error_code ec;
  if (!fs::is_directory(target, ec) || ec) return kStatusError;
  currentDir_ = target;
  return kStatusSuccess;
}

uint8_t ExpansionMock::makeSdDir(std::vector<uint8_t>& window) {
  std::string name = readLengthPrefixedString(window);
  if (name.empty()) return kStatusError;
  fs::path target = resolvePath(name);
  if (target.empty()) return kStatusError;
  std::error_code ec;
  bool created = fs::create_directory(target, ec);
  return (created && !ec) ? kStatusSuccess : kStatusError;
}

uint8_t ExpansionMock::removeSdDir(std::vector<uint8_t>& window) {
  std::string name = readLengthPrefixedString(window);
  if (name.empty()) return kStatusError;
  fs::path target = resolvePath(name);
  if (target.empty()) return kStatusError;
  std::error_code ec;
  // fs::remove only removes an empty directory (or a single file) -- never
  // recurses -- matching real emFile's own FS_RmDir semantics exactly
  // (fails outright on a non-empty directory rather than deleting its
  // contents).
  bool removed = fs::remove(target, ec);
  return (removed && !ec) ? kStatusSuccess : kStatusError;
}

uint8_t ExpansionMock::getSdCwd(std::vector<uint8_t>& window) {
  if (rootDir_.empty()) return kStatusError;
  // Mirrors main.c's own GET_SD_CWD response format (length-prefixed into
  // EXP_SCRATCH_PAGE) -- reports the path *relative to the SD root*
  // (e.g. "/" at the root, "/SUBDIR" after changeSdDir("SUBDIR")), not a
  // real host filesystem path, since that's what's actually meaningful to
  // a PC-1500 user; the host rootDir_ location is a pc1500emu/testing
  // implementation detail. This is a mock convention, not verified
  // against what the real emFile FS_GetCWD returns on real hardware
  // (likely includes its own volume-name prefix) -- fine here since
  // SDPWD_ROUTINE just blits back whatever text comes over the wire,
  // with no parsing on the ROM side either way.
  std::error_code ec;
  fs::path rel = fs::relative(currentDir_, rootDir_, ec);
  if (ec) return kStatusError;
  std::string cwd = convertTildeToPlus("/" + (rel == "." ? std::string() : rel.generic_string()));
  writeLengthPrefixedString(cwd, window, kScratchOffset);
  return kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_COPY_SD_FILE case: two fixed
// kTwoNameSlotLen-byte slots back-to-back at window offset 0 (source, then
// destination) -- see expansion_mock.h's own comment on kTwoNameSlotLen
// for why fixed-width. Both source and destination are full paths now
// (resolvePath); if the destination resolves to an existing directory,
// the real target is that directory plus the source's own basename
// (resolveCopyOrMoveDestination), matching Unix cp's own "copy INTO a
// directory" behavior. Overwriting an existing destination is confirmed
// first by the ROM (EXP_COMMAND_CHECK_SD_COPY_MOVE_DEST_EXISTS, below)
// unless -Y was given -- this command itself always overwrites
// unconditionally, same as fs::copy_options::overwrite_existing always
// has; the confirmation gate lives entirely on the ROM side.
uint8_t ExpansionMock::copySdFile(std::vector<uint8_t>& window) {
  std::string srcArg = readLengthPrefixedString(window, 0);
  std::string destArg = readLengthPrefixedString(window, kTwoNameSlotLen);
  if (srcArg.empty() || destArg.empty()) return kStatusError;
  fs::path srcPath = resolvePath(srcArg);
  if (srcPath.empty()) return kStatusError;
  std::error_code ec;
  if (!fs::is_regular_file(srcPath, ec) || ec) return kStatusError;
  fs::path destPath = resolveCopyOrMoveDestination(srcPath.filename().string(), destArg);
  if (destPath.empty()) return kStatusError;
  bool copied = fs::copy_file(srcPath, destPath, fs::copy_options::overwrite_existing, ec);
  return (copied && !ec) ? kStatusSuccess : kStatusError;
}

// Ported from main.c's EXP_COMMAND_MOVE_SD_FILE case -- same wire layout
// and destination resolution as copySdFile above. fs::rename mirrors
// POSIX rename() semantics (silently replaces an existing destination).
uint8_t ExpansionMock::moveSdFile(std::vector<uint8_t>& window) {
  std::string srcArg = readLengthPrefixedString(window, 0);
  std::string destArg = readLengthPrefixedString(window, kTwoNameSlotLen);
  if (srcArg.empty() || destArg.empty()) return kStatusError;
  fs::path srcPath = resolvePath(srcArg);
  if (srcPath.empty()) return kStatusError;
  std::error_code ec;
  if (!fs::is_regular_file(srcPath, ec) || ec) return kStatusError;
  fs::path destPath = resolveCopyOrMoveDestination(srcPath.filename().string(), destArg);
  if (destPath.empty()) return kStatusError;
  fs::rename(srcPath, destPath, ec);
  return ec ? kStatusError : kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_CHECK_SD_COPY_MOVE_DEST_EXISTS case:
// same wire layout and destination resolution as copySdFile/moveSdFile
// above (shared, since the resolution logic -- including directory-target
// basename-join -- is identical for both) -- SUCCESS means the real
// (resolved) target already exists, so SDCP_ROUTINE/SDMV_ROUTINE (rom.asm)
// know to show the overwrite-confirmation prompt unless -Y was given.
uint8_t ExpansionMock::checkSdCopyMoveDestExists(std::vector<uint8_t>& window) {
  std::string srcArg = readLengthPrefixedString(window, 0);
  std::string destArg = readLengthPrefixedString(window, kTwoNameSlotLen);
  if (srcArg.empty() || destArg.empty()) return kStatusError;
  fs::path srcPath = resolvePath(srcArg);
  if (srcPath.empty()) return kStatusError;
  fs::path destPath = resolveCopyOrMoveDestination(srcPath.filename().string(), destArg);
  if (destPath.empty()) return kStatusError;
  std::error_code ec;
  return (fs::exists(destPath, ec) && !ec) ? kStatusSuccess : kStatusError;
}

void ExpansionMock::closeSdChannelAt(int index) {
  SdChannel& ch = channels_[index];
  if (ch.isOpen) {
    ch.file.close();
    ch.file.clear();
  }
  ch.isOpen = false;
  ch.name.clear();
  ch.readPos = 0;
  ch.bytePos = 0;
}

// Ported from main.c's EXP_COMMAND_SD_OPEN_CHANNEL case: window[0]=channel
// (1-kMaxSdChannels), then a length-prefixed filename at window[1]. Opens
// for combined read+append (creating the file if it doesn't exist, never
// truncating one that does) -- SDPRINT#/SDINPUT#/SDSKIP# all operate on
// whatever's already there. Reusing an already-open channel number closes
// it first, matching SDOPEN's own documented behavior.
uint8_t ExpansionMock::openSdChannel(std::vector<uint8_t>& window) {
  if (window.empty()) return kStatusError;
  uint8_t channel = window[0];
  if (channel < 1 || channel > kMaxSdChannels) return kStatusError;
  std::string name = readLengthPrefixedString(window, 1);
  if (name.empty()) return kStatusError;
  fs::path path = resolvePath(name);
  if (path.empty()) return kStatusError;

  // The mode byte after the name (monitor.c): READ needs an existing file
  // and refuses writes; WRITE creates one if needed, keeping what's there.
  size_t modeAt = 3 + name.size();
  bool writable = modeAt < window.size() && window[modeAt] == kSdOpenWrite;

  int index = channel - 1;
  closeSdChannelAt(index);

  SdChannel& ch = channels_[index];
  ch.file.open(path, writable ? std::ios::binary | std::ios::in | std::ios::out : std::ios::binary | std::ios::in);
  if (!ch.file.is_open() && writable) {
    // Doesn't exist yet -- plain in|out can't create a file on most
    // implementations, so create it out-only first, then reopen in|out.
    ch.file.clear();
    ch.file.open(path, std::ios::binary | std::ios::out);
    ch.file.close();
    ch.file.clear();
    ch.file.open(path, std::ios::binary | std::ios::in | std::ios::out);
  }
  if (!ch.file.is_open()) return kStatusError;
  ch.isOpen = true;
  ch.writable = writable;
  ch.name = name;
  ch.path = path;
  ch.readPos = 0;
  ch.bytePos = 0;
  return kStatusSuccess;
}

// Ported from monitor.c's EXP_COMMAND_SD_READ_BYTES/WRITE_BYTES case:
// [channel][pos, 4 BE][len, 2 BE]; pos kSdPosCurrent = the channel's byte
// position. A read leaves the bytes at window[0..] and the count at the
// length port (kStatusEof for none); a write takes them from
// window[kSdBytesData..] and writes at the position, growing the file past
// its end. Either way the position moves past them.
uint8_t ExpansionMock::sdChannelBytes(uint8_t cmd, std::vector<uint8_t>& window) {
  if (window.size() < static_cast<size_t>(kLengthPortOffset) + 2) return kStatusError;
  uint8_t channel = window[0];
  uint32_t pos = static_cast<uint32_t>(window[1]) << 24 | static_cast<uint32_t>(window[2]) << 16 |
                 static_cast<uint32_t>(window[3]) << 8 | window[4];
  uint16_t len = static_cast<uint16_t>(window[5] << 8 | window[6]);
  if (channel < 1 || channel > kMaxSdChannels || !channels_[channel - 1].isOpen || len > kMaxTransferLen ||
      (cmd != kCommandSdReadBytes && !channels_[channel - 1].writable))
    return kStatusError;
  SdChannel& ch = channels_[channel - 1];
  if (pos == kSdPosCurrent) pos = ch.bytePos;
  ch.file.clear();
  ch.file.seekg(0, std::ios::end);
  uint32_t size = static_cast<uint32_t>(ch.file.tellg());
  uint32_t done = 0;
  if (cmd == kCommandSdReadBytes) {
    if (pos < size) {
      done = std::min<uint32_t>(len, size - pos);
      ch.file.seekg(pos);
      ch.file.read(reinterpret_cast<char*>(window.data()), done);
      if (!ch.file.good()) return kStatusError;
    }
    window[kLengthPortOffset] = static_cast<uint8_t>(done >> 8);
    window[kLengthPortOffset + 1] = static_cast<uint8_t>(done);
  } else {
    if (pos > size) {  // FatFs's f_lseek grows the file; so does this
      ch.file.seekp(size);
      std::vector<char> zeros(pos - size, 0);
      ch.file.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    }
    ch.file.seekp(pos);
    ch.file.write(reinterpret_cast<const char*>(window.data() + kSdBytesData), len);
    if (!ch.file.good()) return kStatusError;
    ch.file.flush();
    done = len;
  }
  ch.bytePos = pos + done;
  return cmd == kCommandSdReadBytes && done == 0 && len != 0 ? kStatusEof : kStatusSuccess;
}

// Ported from monitor.c's EXP_COMMAND_SD_CHANNEL_INFO: [channel] ->
// [byte position, 4 BE][file size, 4 BE].
uint8_t ExpansionMock::sdChannelInfo(std::vector<uint8_t>& window) {
  if (window.size() < 8) return kStatusError;
  uint8_t channel = window[0];
  if (channel < 1 || channel > kMaxSdChannels || !channels_[channel - 1].isOpen) return kStatusError;
  SdChannel& ch = channels_[channel - 1];
  ch.file.clear();
  ch.file.seekg(0, std::ios::end);
  uint32_t size = static_cast<uint32_t>(ch.file.tellg());
  for (int i = 0; i < 4; i++) {
    window[i] = static_cast<uint8_t>(ch.bytePos >> (24 - 8 * i));
    window[4 + i] = static_cast<uint8_t>(size >> (24 - 8 * i));
  }
  return kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_SD_CLOSE_CHANNEL case: window[0]=channel,
// or 0 to close every open channel.
uint8_t ExpansionMock::closeSdChannel(std::vector<uint8_t>& window) {
  if (window.empty()) return kStatusError;
  uint8_t channel = window[0];
  if (channel == 0) {
    for (int i = 0; i < kMaxSdChannels; i++) closeSdChannelAt(i);
    return kStatusSuccess;
  }
  if (channel > kMaxSdChannels) return kStatusError;
  closeSdChannelAt(channel - 1);
  return kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_SD_LIST_CHANNELS case: reuses
// EXP_COMMAND_LIST_SD_DIR's own wire format exactly (see listSdDir's own
// comment) so rom.asm's existing SD_LIST_INIT/SD_LIST_DISPLAY browse
// machinery can draw it unmodified -- one record per open channel, name
// field showing "<n>:<filename>".
uint8_t ExpansionMock::listSdChannels(std::vector<uint8_t>& window) {
  uint16_t count = 0;
  for (int i = 0; i < kMaxSdChannels && count < kDirMaxEntries; i++) {
    if (!channels_[i].isOpen) continue;
    size_t entryOffset = 2 + static_cast<size_t>(count) * kDirRecordSize;
    if (entryOffset + kDirRecordSize > window.size()) break;
    std::string label = std::to_string(i + 1) + ":" + channels_[i].name;
    for (int j = 0; j < kDirNameLen; j++) {
      window[entryOffset + j] = (j < static_cast<int>(label.size()))
                                     ? static_cast<uint8_t>(label[j])
                                     : static_cast<uint8_t>(' ');
    }
    // Size-text field left blank -- an open channel doesn't have a
    // meaningful "size" the way a directory entry does.
    for (int j = 0; j < kDirSizeTextLen; j++) {
      window[entryOffset + kDirNameLen + j] = static_cast<uint8_t>(' ');
    }
    size_t binOffset = entryOffset + kDirNameLen + kDirSizeTextLen;
    for (int j = 0; j < 4; j++) window[binOffset + j] = 0;
    count++;
  }
  if (window.size() >= 2) {
    window[0] = static_cast<uint8_t>(count >> 8);
    window[1] = static_cast<uint8_t>(count & 0xFF);
  }
  size_t summaryOffset = 2 + static_cast<size_t>(count) * kDirRecordSize;
  if (summaryOffset + kSummaryLineLen <= window.size()) {
    std::string summary = std::to_string(count) + " OPEN";
    writeText(summary, window, summaryOffset, kSummaryLineLen);
  }
  return kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_SD_WRITE_VALUE case: window[0]=channel,
// window[1..]=one chunk (['N']+8 bytes, or ['S']+1-byte length+that many
// bytes -- see PC_EXP.h's own comment) built by rom.asm from a looked-up
// variable's own storage. This mock never interprets the payload, just
// appends the whole chunk's bytes to the end of the channel's file,
// regardless of the channel's own read position.
uint8_t ExpansionMock::writeSdValue(std::vector<uint8_t>& window) {
  if (window.empty()) return kStatusError;
  uint8_t channel = window[0];
  if (channel < 1 || channel > kMaxSdChannels) return kStatusError;
  SdChannel& ch = channels_[channel - 1];
  if (!ch.isOpen || !ch.writable) return kStatusError;
  if (window.size() < 2) return kStatusError;
  uint8_t tag = window[1];
  size_t chunkLen;
  if (tag == 'N') {
    chunkLen = 1 + 8;
  } else if (tag == 'S') {
    if (window.size() < 3) return kStatusError;
    chunkLen = 1 + 1 + window[2];
  } else {
    return kStatusError;
  }
  if (window.size() < 1 + chunkLen) return kStatusError;
  ch.file.clear();
  ch.file.seekp(0, std::ios::end);
  ch.file.write(reinterpret_cast<const char*>(window.data() + 1), static_cast<std::streamsize>(chunkLen));
  if (!ch.file.good()) return kStatusError;
  ch.file.flush();
  return kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_SD_READ_VALUE case: window[0]=channel
// (request); response overwrites window[0..] with the next chunk read
// from the channel's own persistent read position (advanced past it on
// return, independent of writeSdValue's own always-append behavior), or
// kStatusEof if the channel has no more stored values.
uint8_t ExpansionMock::readSdValue(std::vector<uint8_t>& window) {
  if (window.empty()) return kStatusError;
  uint8_t channel = window[0];
  if (channel < 1 || channel > kMaxSdChannels) return kStatusError;
  SdChannel& ch = channels_[channel - 1];
  if (!ch.isOpen) return kStatusError;
  ch.file.clear();
  ch.file.seekg(static_cast<std::streamoff>(ch.readPos), std::ios::beg);
  char tag = 0;
  ch.file.read(&tag, 1);
  if (ch.file.gcount() != 1) return kStatusEof;
  size_t payloadLen;
  if (tag == 'N') {
    payloadLen = 8;
  } else if (tag == 'S') {
    char lenByte = 0;
    ch.file.read(&lenByte, 1);
    if (ch.file.gcount() != 1) return kStatusEof;  // truncated chunk -- treat as EOF
    payloadLen = static_cast<uint8_t>(lenByte);
  } else {
    return kStatusError;  // corrupt file
  }
  std::vector<char> payload(payloadLen);
  if (payloadLen > 0) {
    ch.file.read(payload.data(), static_cast<std::streamsize>(payloadLen));
    if (static_cast<size_t>(ch.file.gcount()) != payloadLen) return kStatusEof;
  }
  size_t pos = 0;
  window[pos++] = static_cast<uint8_t>(tag);
  if (tag == 'S') {
    if (window.size() < pos + 1) return kStatusError;
    window[pos++] = static_cast<uint8_t>(payloadLen);
  }
  for (size_t i = 0; i < payloadLen && pos < window.size(); i++) {
    window[pos++] = static_cast<uint8_t>(payload[i]);
  }
  ch.readPos = static_cast<uint32_t>(ch.file.tellg());
  return kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_SD_SKIP_VALUES case: window[0]=channel,
// window[1..2]=count (2-byte BE). Advances the channel's read position
// past that many whole chunks without transferring their content --
// reads each chunk's own tag/length bytes only, using them to compute how
// far to seek. If the channel runs out before finishing the count, the
// read position is left completely unchanged (all-or-nothing) and
// kStatusError is returned -- SDSKIP# (rom.asm) raises a real ERROR 40
// for that.
uint8_t ExpansionMock::skipSdValues(std::vector<uint8_t>& window) {
  if (window.size() < 3) return kStatusError;
  uint8_t channel = window[0];
  if (channel < 1 || channel > kMaxSdChannels) return kStatusError;
  SdChannel& ch = channels_[channel - 1];
  if (!ch.isOpen) return kStatusError;
  uint16_t count = (static_cast<uint16_t>(window[1]) << 8) | window[2];

  uint32_t pos = ch.readPos;
  for (uint16_t i = 0; i < count; i++) {
    ch.file.clear();
    ch.file.seekg(static_cast<std::streamoff>(pos), std::ios::beg);
    char tag = 0;
    ch.file.read(&tag, 1);
    if (ch.file.gcount() != 1) return kStatusError;  // ran out -- readPos left unchanged
    if (tag == 'N') {
      pos += 1 + 8;
    } else if (tag == 'S') {
      char lenByte = 0;
      ch.file.read(&lenByte, 1);
      if (ch.file.gcount() != 1) return kStatusError;
      pos += 1 + 1 + static_cast<uint8_t>(lenByte);
    } else {
      return kStatusError;  // corrupt file
    }
  }
  ch.readPos = pos;
  return kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_VALIDATE_SD_NAME case (and, before that,
// from the LH5801 state machine that used to live in rom.asm's
// SD_PARSE_QUOTED_NAME) -- see this method's own header comment for the
// exact per-'/'-segment 8.3 shape rule. window[0..1]=length (2-byte BE),
// window[2..]=the raw characters, folded/validated in place on success.
uint8_t ExpansionMock::validateAndFoldSdName(std::vector<uint8_t>& window) {
  if (window.size() < 2) return kStatusError;
  size_t nameLen = (static_cast<size_t>(window[0]) << 8) | window[1];
  if (nameLen == 0 || window.size() < 2 + nameLen) return kStatusError;

  uint8_t nameCount = 0, extCount = 0;
  bool dotSeen = false, dotOnly = true;
  for (size_t i = 0; i < nameLen; i++) {
    uint8_t c = window[2 + i];
    if (c >= 'a' && c <= 'z') c = static_cast<uint8_t>(c - 'a' + 'A');
    if (c == '/') {
      nameCount = 0;
      extCount = 0;
      dotSeen = false;
      dotOnly = true;
    } else if (c == '.') {
      if (dotOnly) {
        // "." or ".." so far -- allow, don't touch counters
      } else if (dotSeen) {
        return kStatusError;  // second '.' in a real name
      } else {
        dotSeen = true;
      }
    } else {
      dotOnly = false;
      if (!dotSeen) {
        if (++nameCount > 8) return kStatusError;
      } else {
        if (++extCount > 3) return kStatusError;
      }
    }
    window[2 + i] = c;
  }
  return kStatusSuccess;
}

// STAGE/Remap mock commands -- see setRomImage()/remapActive()'s own
// comments in expansion_mock.h. Kept in sync by hand with the real RP2350
// firmware's monitor.c DoCommand() cases for these same commands.

uint8_t ExpansionMock::romFromMcu(std::vector<uint8_t>& /*window*/) {
  // Real board also clears GP1 write-enable and resets romCopyActive as a
  // safety measure -- this doubles as STAGE's own mid-copy/checksum-
  // failure recovery path, not just a normal mode switch. The mock has no
  // separate write-enable concept (see romCopyGetBlock's own comment), so
  // clearing remapActive_ + romCopyActive_ is the whole of it here.
  remapActive_ = false;
  romCopyActive_ = false;
  romStagedVerified_ = false;
  return kStatusSuccess;
}

uint8_t ExpansionMock::romFromSram(std::vector<uint8_t>& /*window*/) {
  remapActive_ = true;
  return kStatusSuccess;
}

uint8_t ExpansionMock::romCopyBegin(std::vector<uint8_t>& /*window*/) {
  // Real board sets GreenPAK1's Remap + write-enable and GreenPAK2's
  // Remap over I2C, then reads them back to confirm before reporting
  // success -- no I2C here, so no failure mode to model; this mock always
  // succeeds (a deliberate scope choice: it's testing ROM-side sequencing/
  // logic bugs, not GreenPAK I2C failure handling).
  remapActive_ = true;
  romCopyActive_ = true;
  romCopyBlockIndex_ = 0;
  romStagedVerified_ = false;
  romCopyBeginCount_++;
  return kStatusSuccess;
}

uint8_t ExpansionMock::romCopyGetBlock(std::vector<uint8_t>& window) {
  if (!romCopyActive_ || romCopyBlockIndex_ >= 6) return kStatusError;
  size_t srcOffset = static_cast<size_t>(romCopyBlockIndex_) * kMaxTransferLen;
  for (int i = 0; i < kMaxTransferLen; i++) {
    uint8_t b = (srcOffset + static_cast<size_t>(i) < romImage_.size())
                    ? romImage_[srcOffset + static_cast<size_t>(i)]
                    : 0xFF;
    if (static_cast<size_t>(i) < window.size()) window[static_cast<size_t>(i)] = b;
  }
  // Same additive-checksum algorithm as the real board's ComputeBlockChecksum()
  // -- 16-bit unsigned wraparound, no multiply (the LH5801 has none).
  uint16_t checksum = 0;
  for (int i = 0; i < kMaxTransferLen; i++) {
    checksum = static_cast<uint16_t>(checksum + window[static_cast<size_t>(i)]);
  }
  if (window.size() > static_cast<size_t>(kBlockChecksumOffset) + 1) {
    window[static_cast<size_t>(kBlockChecksumOffset)] = static_cast<uint8_t>(checksum >> 8);
    window[static_cast<size_t>(kBlockChecksumOffset) + 1] = static_cast<uint8_t>(checksum & 0xFF);
  }
  romCopyBlockIndex_++;
  return kStatusSuccess;
}

uint8_t ExpansionMock::romCopyFinish(std::vector<uint8_t>& window) {
  if (window.size() < 2) return kStatusError;
  uint16_t reported = static_cast<uint16_t>((window[0] << 8) | window[1]);
  // Compares against romImage_ (the MCU's own known-good copy), NOT sram_
  // -- matching the real board's own ComputeRomChecksum(), which sums its
  // own buffer, never actually reading the external SRAM chip for this
  // check. The ROM's own report is trusted to reflect what it wrote (and
  // separately confirmed along the way, per-block, by LOG_BLOCK_CHECKSUM).
  //
  // Must sum over all 6 blocks (6*kMaxTransferLen bytes), padding with 0xFF
  // past romImage_'s own real length -- exactly matching romCopyGetBlock's
  // own padding for any block whose range extends past the file's actual
  // content (romImage_ is rom_8800.bin, typically shorter than the full 6K
  // ROM region, since the assembler doesn't emit trailing unused bytes).
  // Previously only summed romImage_ itself: internally inconsistent with
  // GET_BLOCK's own padding, so the ROM's own accumulated checksum (built
  // from what GET_BLOCK actually served, padding included) could never
  // match -- confirmed live: all 6 per-block LOG_BLOCK_CHECKSUM checks
  // passed, but FINISH failed every time, on a real board+ROM combination
  // with nothing else wrong. Found 2026-09-23 testing STAGE DEBUG after
  // fixing the data-window-loading gap that made this reachable at all.
  constexpr size_t kTotalRomBytes = 6 * static_cast<size_t>(kMaxTransferLen);
  uint16_t computed = 0;
  for (size_t i = 0; i < kTotalRomBytes; i++) {
    uint8_t b = (i < romImage_.size()) ? romImage_[i] : 0xFF;
    computed = static_cast<uint16_t>(computed + b);
  }
  romCopyActive_ = false;
  romStagedVerified_ = (reported == computed);
  return (reported == computed) ? kStatusSuccess : kStatusError;
}

uint8_t ExpansionMock::romGetMode(std::vector<uint8_t>& window) {
  if (window.size() < 3) return kStatusError;
  window[0] = remapActive_ ? 1 : 0;
  window[1] = (remapActive_ && romStagedVerified_) ? 1 : 0;
  window[2] = config_[kConfigAutostage] ? 1 : 0;  // MCONF AUTOSTAGE: the boot hook's go-ahead
  // the keyboard driver's arm flags (2026-10-07): bit 0 BLKBD, bit 1 the command history
  window[3] = static_cast<uint8_t>((config_[kConfigBlkbd] ? 1 : 0) | (config_[kConfigHistory] ? 2 : 0));
  return kStatusSuccess;
}

uint8_t ExpansionMock::logBlockChecksum(std::vector<uint8_t>& /*window*/) {
  // Diagnostic only on real hardware (logged via mcu_log_error/_info, never
  // gates STAGE's own outcome) -- accept-and-succeed is a faithful mock.
  return kStatusSuccess;
}

uint8_t ExpansionMock::stageByteMismatch(std::vector<uint8_t>& /*window*/) {
  // Diagnostic only, same as logBlockChecksum above.
  return kStatusSuccess;
}

// Ported from main.c's EXP_COMMAND_GET_SD_DF_TEXT case: pre-rendered
// "<free>F / <total>T" text, matching listSdDir's own summary-line "B"/"F"
// suffix convention -- the ROM has no decimal-to-ASCII conversion of its
// own, so this arrives pre-formatted rather than as the raw 4-byte values
// getSdFreeSpace/getSdVolumeSize return. Kept in sync by hand with
// main.c's own EXP_COMMAND_GET_SD_DF_TEXT case, same caveat as
// listSdDir's own summary line.
uint8_t ExpansionMock::getSdDfText(std::vector<uint8_t>& window) {
  if (rootDir_.empty()) return kStatusError;
  std::error_code ec;
  fs::space_info info = fs::space(rootDir_, ec);
  if (ec) return kStatusError;
  uint32_t freeBytes = static_cast<uint32_t>(info.available);
  uint32_t totalBytes = static_cast<uint32_t>(info.capacity);
  std::string text = std::to_string(freeBytes) + "F / " + std::to_string(totalBytes) + "T";
  writeLengthPrefixedString(text, window, kScratchOffset);
  return kStatusSuccess;
}

#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
::kbd_seq* ExpansionMock::kbdState() {
  if (!kbd_) {
    kbd_ = std::unique_ptr<::kbd_seq, void (*)(::kbd_seq*)>(new ::kbd_seq, [](::kbd_seq* s) { delete s; });
    kbd_seq_init(kbd_.get());
  }
  return kbd_.get();
}

bool ExpansionMock::kbdChar(char c) {
  std::lock_guard<std::mutex> lock(kbdMutex_);
  return kbd_seq_char(kbdState(), c);
}

bool ExpansionMock::kbdTap(uint8_t matrixIndex, bool shifted) {
  std::lock_guard<std::mutex> lock(kbdMutex_);
  return kbd_seq_tap(kbdState(), matrixIndex, shifted);
}

void ExpansionMock::kbdHold(uint8_t matrixIndex, bool down) {
  std::lock_guard<std::mutex> lock(kbdMutex_);
  kbd_seq_hold(kbdState(), matrixIndex, down, kbdNowMs());
}

void ExpansionMock::kbdBreak() {
  std::lock_guard<std::mutex> lock(kbdMutex_);
  kbd_seq_break(kbdState());
}

void ExpansionMock::kbdReport(const uint8_t report[8]) {
  std::lock_guard<std::mutex> lock(kbdMutex_);
  kbd_seq_report(kbdState(), report, kbdNowMs());
}

bool ExpansionMock::kbdBusy() {
  std::lock_guard<std::mutex> lock(kbdMutex_);
  return kbd_ && kbd_seq_busy(kbd_.get());
}

uint8_t ExpansionMock::kbdKeyCell() {
  std::lock_guard<std::mutex> lock(kbdMutex_);
  return kbd_ ? kbd_seq_key(kbd_.get(), kbdNowMs()) : 0;
}

uint8_t ExpansionMock::kbdBreakCell() {
  std::lock_guard<std::mutex> lock(kbdMutex_);
  return kbd_ ? kbd_->break_count : 0;
}
#else
::kbd_seq* ExpansionMock::kbdState() { return nullptr; }
bool ExpansionMock::kbdChar(char) { return false; }
bool ExpansionMock::kbdTap(uint8_t, bool) { return false; }
void ExpansionMock::kbdHold(uint8_t, bool) {}
void ExpansionMock::kbdBreak() {}
void ExpansionMock::kbdReport(const uint8_t*) {}
bool ExpansionMock::kbdBusy() { return false; }
uint8_t ExpansionMock::kbdKeyCell() { return 0; }
uint8_t ExpansionMock::kbdBreakCell() { return 0; }
#endif

uint8_t ExpansionMock::ztermCommand(std::vector<uint8_t>& window) {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  if (!zterm_) zterm_ = std::make_unique<ZtermState>();
  ZtermState& z = *zterm_;
  static const zt_store_t kStore = {
      nullptr,
      [](void* c) { static_cast<ZtermState*>(c)->text.clear(); },
      [](void* c, const uint8_t* d, uint16_t n) {
        auto& t = static_cast<ZtermState*>(c)->text;
        t.insert(t.end(), d, d + n);
      },
      [](void*) -> uint32_t { return 0; },
      [](void* c) -> uint32_t { return static_cast<uint32_t>(static_cast<ZtermState*>(c)->text.size()); },
      [](void* c, uint32_t pos) -> uint8_t {
        auto& t = static_cast<ZtermState*>(c)->text;
        return pos < t.size() ? t[pos] : 0;
      },
      [](void* c) -> uint16_t { return static_cast<ZtermState*>(c)->seed; },
      [](void* c, uint8_t id) -> uint16_t {  // as zterm_session.c: the FL store's ZWRAP
        fl_flash_t flash = flStore(*static_cast<ZtermState*>(c)->flFlash);
        return id == ZT_SETTING_WRAP ? fl_get_flag(&flash, ZT_WRAP_KEY, true) : 0;
      },
      [](void* c, uint8_t id, uint16_t value) {
        fl_flash_t flash = flStore(*static_cast<ZtermState*>(c)->flFlash);
        if (id == ZT_SETTING_WRAP) fl_set_flag(&flash, ZT_WRAP_KEY, value != 0);
      },
      [](void* c) -> uint8_t {  // as zterm_session.c: the directory, in listing order
        auto* z = static_cast<ZtermState*>(c);
        z->dir.clear();
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(z->cwd, ec)) {
          if (z->dir.size() >= 255) break;
          bool isDir = e.is_directory();
          if (!isDir && !e.is_regular_file()) continue;
          std::string name = e.path().filename().string();
          if (name.size() > 16) continue;
          z->dir.push_back({name, isDir, isDir ? 0 : static_cast<uint64_t>(e.file_size(ec))});
        }
        return static_cast<uint8_t>(z->dir.size());
      },
      [](void* c, uint8_t i, uint8_t* line, uint8_t* nameLen) {
        auto* z = static_cast<ZtermState*>(c);
        const auto& e = z->dir[i];
        std::memset(line, ' ', ZT_WIDTH);
        std::memcpy(line, e.name.data(), e.name.size());
        std::string size = e.dir ? "<DIR>" : std::to_string(e.size);
        if (size.size() <= ZT_WIDTH - 16) std::memcpy(line + ZT_WIDTH - size.size(), size.data(), size.size());
        *nameLen = static_cast<uint8_t>(e.name.size());
      },
  };
  zt_store_t store = kStore;
  store.ctx = &z;
  z.flFlash = &flFlash_;
  z.cwd = currentDir_;
  if (window[0] == kZtermOpen) {  // the story's path, for a POWMAN wake
    uint8_t channel = window[1];
    z.storyPath.clear();
    if (channel >= 1 && channel <= kMaxSdChannels && channels_[channel - 1].isOpen)
      z.storyPath = channels_[channel - 1].path;
  }
  static const bool log = std::getenv("ZTERMLOG") != nullptr;
  if (log) std::fprintf(stderr, "ZTERM %u %02X %02X %02X\n", window[0], window[1], window[2], window[3]);
  bool open = window[0] == kZtermOpen;
  uint8_t status = zterm_command(&z.zt, &store, window.data());
  if (open && status == kStatusSuccess)  // FILE's first name, as zterm_session.c
    zterm_default_save_name(&z.zt, z.storyPath.string().c_str());
  if (log && window.size() > 40)
    std::fprintf(stderr, "  -> %02X state %u \"%.26s\" len %u\n", status, window[0],
                 reinterpret_cast<const char*>(window.data() + 1), window[27]);
  // The game to the screen, as zterm_session.c's to_screen().
  uint32_t gen = screen_generation();
  if (gen != z.mirrorGen) {
    zterm_mirror_restart(&z.mirror);
    z.mirrorGen = gen;
  }
  screen_watch_mute(z.zt.open);
  std::vector<uint8_t> payload(256);
  while (uint16_t n = zterm_mirror_next(&z.mirror, &z.mirrorPending, &z.zt, &store, payload.data(),
                                        static_cast<uint16_t>(payload.size()))) {
    screen_records(payload.data(), n);
    zterm_mirror_sent(&z.mirror, &z.mirrorPending);
  }
  screenPoll();
  return status;
#else
  (void)window;
  return kStatusNotImplemented;
#endif
}

std::string ExpansionMock::ztermTranscript() const {
  if (!zterm_) return {};
  return std::string(zterm_->text.begin(), zterm_->text.end());
}

void ExpansionMock::setZtermSeed(uint16_t seed) {
  if (!zterm_) zterm_ = std::make_unique<ZtermState>();
  zterm_->seed = seed;
}

void ExpansionMock::simulatePowmanWake() {
  // The ROM image back from flash: the keyboard loop KBD_INSTALL patched in
  // is gone (STAGE RAM after this must put it back -- 2026-10-30).
  kbdLoopInstalled_.store(false, std::memory_order_release);
  romImage_ = romImageBuilt_;
  gpioReset();  // the restart leaves every pin an input (gpio_user.h)
  reopenAfterPowmanPrepare();
}

// PreparePowman() closed every SDOPEN channel and saved ZIP's console; the
// first command after a POWMAN wake -- or a cancelled POWMAN -- reopens
// them, names and cursors kept (monitor.c ResumeChannels(), ResumeZterm()).
void ExpansionMock::reopenAfterPowmanPrepare() {
  for (SdChannel& ch : channels_) {
    if (!ch.isOpen) continue;
    reopenPending_ = true;
    ch.file.close();
    ch.file.open(ch.path, ch.writable ? std::ios::binary | std::ios::in | std::ios::out
                                      : std::ios::binary | std::ios::in);
    ch.isOpen = ch.file.is_open();
  }
  if (!zterm_) return;
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  ZtermState& z = *zterm_;
  z.saved = z.zt;               // the session record, written before the sleep
  zterm_init(&z.zt);            // the RAM state, gone
  z.zt = z.saved;               // ...and read back at the wake
  // No mute here: as zterm_session_resume() (2026-11-17), the game's next
  // command mutes BASIC's buffers -- a stale "open" record muted them for good.
  if (z.zt.open && !z.storyPath.empty() && z.zt.story_channel >= 1 && z.zt.story_channel <= kMaxSdChannels &&
      !channels_[z.zt.story_channel - 1].isOpen) {
    SdChannel& ch = channels_[z.zt.story_channel - 1];
    ch.file.open(z.storyPath, std::ios::binary | std::ios::in);
    ch.isOpen = ch.file.is_open();
    ch.writable = false;
    ch.path = z.storyPath;
    ch.readPos = 0;
    ch.bytePos = 0;
  }
#endif
}

ExpansionMock::ExpansionMock() {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  fl_forget();  // fl_store.c's copy is a global: this mock's flash is new
#endif
  screenReset();  // screen.c's too
  gpioReset();    // and gpio_user.c's: every pin an input, this mock's HAL
}

ExpansionMock::~ExpansionMock() {
  if (worker_.joinable()) worker_.join();
}

// Real async entry point (2026-09-17, replacing the old synchronous
// processCommand() this file used to have -- dispatchCommand() above is
// what that function's body was renamed to). Mirrors the real RP2350
// firmware's own architecture: core0 (here, the calling/main thread)
// stamps BUSY and hands the command off, never blocking; core1 (here, a
// background std::thread) does the real work -- including, for
// kCommandTestDelay, an actual multi-second sleep -- and reports the
// final status when done. Requested by the user (2026-09-17) after
// finding the old instant-resolution mock couldn't exercise the ROM's
// real HLT/timer-poll wait loop at all, since it always saw a final
// status before the ROM's own ~lda/cpi~ check ever ran.
//
// Synchronization: `window` itself is touched ONLY by whichever thread
// currently "owns" the in-flight command (the worker, from launch until
// its final status write; the main thread the rest of the time) -- by
// the same protocol the real firmware and ROM already rely on (never
// read data bytes until you've observed a non-BUSY status). pendingStatus_
// is the one piece of state genuinely read from both threads at
// unpredictable times, so it's a real std::atomic: the worker's final
// store uses release ordering, Bus::readME0()'s poll (pollStatus()) uses
// acquire, so a caller that waits to see non-BUSY there before reading
// any other window byte is guaranteed to see this command's real result
// data too, with no separate lock needed. Known limitation, acceptable
// for a dev/test tool used interactively by one person: don't unload or
// reconfigure a module while one of its commands is still in flight --
// nothing currently blocks that, and it would leave the worker thread
// writing into a `window` vector that's since been reset out from under
// it.
uint8_t ExpansionMock::runKeywordCommand(uint8_t cmd, void* ctx) {
  auto* self = static_cast<ExpansionMock*>(ctx);
  return self->dispatchCommand(cmd, *self->kwWindow_);
}

// SLEEPTRACE=1 (2026-10-30 diagnosis): every command, unserved write, sleep
// and wake, with the emulated time in microseconds.
static bool sleepTrace() {
  static const bool on = std::getenv("SLEEPTRACE") != nullptr;
  return on;
}

void ExpansionMock::processCommand(uint8_t cmd, std::vector<uint8_t>& window,
                                    size_t instructionOffset) {
  if (sleepTrace())
    std::printf("ST %10.0fus cmd %02X\n", static_cast<double>(emulatedCycles_) * 1e6 / kCpuHz, cmd);
  // The sleep model (setSleepEmulation()): DONE asks for sleep, any other
  // command calls it off; any command ends a wake's wait for one.
  sleepWindow_ = &window;
  sleepInstr_ = instructionOffset;
  sleepRequested_ = cmd == kCommandDone;
  sleepRequestedCycles_ = emulatedCycles_;
  if (cmd == kCommandHistAdd || cmd == kCommandHistBegin) historyAdded_ = true;
  if (cmd == kCommandDone) {
    sleepAfterHistory_ = historyAdded_;
    historyAdded_ = false;
  }
  awaitingFirst_ = false;
  if (sleepState_ == SleepState::DormantWaking) sleepState_ = SleepState::Awake;  // core1: the check, then this
  // The BUSY stamp (the dispatch DMA), at once unless setStampDelay(); the
  // newest command replaces any not yet started, and a running one's
  // status won't be published (monitor.c WriteStatus()).
  {
    std::lock_guard<std::mutex> lock(doneMutex_);
    if (workerActive_) newerWrite_ = true;
    if (stampDelayCycles_ == 0) {
      window[instructionOffset] = kStatusBusy;
      pendingStatus_.store(kStatusBusy, std::memory_order_relaxed);
    } else {
      stampDueCycles_ = emulatedCycles_ + stampDelayCycles_;
    }
  }
  cmdWindow_ = &window;
  cmdInstr_ = instructionOffset;
  pendingCmd_ = cmd;
  pumpCommands();
}

void ExpansionMock::startCommand(uint8_t cmd) {
  std::vector<uint8_t>& window = *cmdWindow_;
  if (worker_.joinable()) worker_.join();
  activeCmd_ = cmd;
  workerActive_ = true;
  workerDone_.store(false, std::memory_order_relaxed);
  commandStartCycles_ = emulatedCycles_;
  commandStartTime_ = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(doneMutex_);
    newerWrite_ = false;
    window[cmdInstr_] = kStatusBusy;  // DoCommand()'s own stamp
    pendingStatus_.store(kStatusBusy, std::memory_order_relaxed);
  }
  worker_ = std::thread(&ExpansionMock::runCommandAsync, this, cmd, &window, cmdInstr_);
}

// The emulation thread: a late BUSY stamp landing, the running command
// finished, then the newest one written started -- not before its stamp is
// in (core0 waits to see it, monitor.c).
void ExpansionMock::pumpCommands() {
  if (stampDueCycles_ != 0 && emulatedCycles_ >= stampDueCycles_) {
    stampDueCycles_ = 0;
    std::lock_guard<std::mutex> lock(doneMutex_);
    if (cmdWindow_) (*cmdWindow_)[cmdInstr_] = kStatusBusy;
    pendingStatus_.store(kStatusBusy, std::memory_order_relaxed);
  }
  if (workerActive_) {
    if (!workerDone_.load(std::memory_order_acquire)) return;
    if (worker_.joinable()) worker_.join();  // waitUntilIdleForTest() may have already
    workerActive_ = false;
    nextStartCycles_ = emulatedCycles_ + forwardCycles_;
  }
  if (pendingCmd_ < 0 || stampDueCycles_ != 0 || emulatedCycles_ < answerFromCycles_ ||
      emulatedCycles_ < nextStartCycles_)
    return;
  if (reopenPending_) {  // the files first (setPowmanReopen())
    reopenPending_ = false;
    nextStartCycles_ = emulatedCycles_ + powmanReopenCycles_;
    if (powmanReopenCycles_ != 0) return;
  }
  uint8_t cmd = static_cast<uint8_t>(pendingCmd_);
  pendingCmd_ = -1;
  startCommand(cmd);
}

void ExpansionMock::waitUntilIdleForTest() {
  for (;;) {
    if (workerActive_ && worker_.joinable()) worker_.join();
    uint64_t next = nextStartCycles_, from = answerFromCycles_;
    nextStartCycles_ = answerFromCycles_ = 0;
    if (stampDueCycles_ != 0) stampDueCycles_ = 1;  // due now
    pumpCommands();
    nextStartCycles_ = (std::max)(nextStartCycles_, next);
    answerFromCycles_ = from;
    if (!workerActive_ && pendingCmd_ < 0) return;
  }
}

void ExpansionMock::simulateColdBoot(bool keepStaged) {
  if (worker_.joinable()) worker_.join();
  workerActive_ = false;
  pendingCmd_ = -1;
  stampDueCycles_ = 0;
  reopenPending_ = false;
  kbdLoopInstalled_.store(false, std::memory_order_release);
  romImage_ = romImageBuilt_;
  for (int i = 0; i < kMaxSdChannels; i++)
    if (channels_[i].isOpen) closeSdChannelAt(i);
  if (zterm_) zterm_->zt.open = false;  // ZIP's console is in RAM; only a POWMAN wake resumes it
  gpioReset();  // every GP* pin an input again
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  fl_forget();  // the FL store is read from flash again
#endif
  currentDir_ = rootDir_;  // FatFs mounts afresh at the root
  resetKeywords();         // keywords.c's state and screen.c's, in RAM
  if (!keepStaged) {
    remapActive_ = false;
    romStagedVerified_ = false;
    romCopyActive_ = false;
  }
  sleepRequested_ = false;
  awaitingFirst_ = false;
  historyAdded_ = sleepAfterHistory_ = false;
  coldBoot_ = true;
  sleepState_ = SleepState::PowmanBooting;
  sleepEventCycles_ = emulatedCycles_ + kColdBootServeCycles;
  answerFromCycles_ = emulatedCycles_ + kColdBootLoopCycles;
}

void ExpansionMock::runCommandAsync(uint8_t cmd, std::vector<uint8_t>* window,
                                     size_t instructionOffset) {
  uint8_t status = dispatchCommand(cmd, *window);
  static const bool log = std::getenv("CMDLOG") != nullptr;  // every command and its answer, in ms
  if (log)
    std::fprintf(stderr, "CMD %02X [%02X %02X %02X %02X] -> %02X @%llu\n", cmd, (*window)[0], (*window)[1],
                 (*window)[2], (*window)[3], status, static_cast<unsigned long long>(emulatedCycles_ / 1300));
  {
    // Overtaken by a newer write: the cell keeps its BUSY (monitor.c
    // WriteStatus()).
    std::lock_guard<std::mutex> lock(doneMutex_);
    if (!newerWrite_) {
      (*window)[instructionOffset] = status;
      pendingStatus_.store(status, std::memory_order_release);
    }
  }
  workerDone_.store(true, std::memory_order_release);
  doneCv_.notify_all();
}

// A write while the window isn't served (setSleepEmulation()): lost; and
// asleep, the wake -- unless missWakes() says this one is missed.
void ExpansionMock::windowWriteUnserved(std::vector<uint8_t>& window, size_t instructionOffset) {
  sleepWindow_ = &window;
  sleepInstr_ = instructionOffset;
  if (sleepTrace())
    std::printf("ST %10.0fus unserved write, state %d\n", static_cast<double>(emulatedCycles_) * 1e6 / kCpuHz,
                static_cast<int>(sleepState_));
  if (sleepState_ == SleepState::PowmanPreparing) {  // latched: CancelPowman() once prepared
    powmanLatched_ = true;
    return;
  }
  if (sleepState_ == SleepState::Dormant && dormantWakeAsAlarm_ && config_[kConfigPowmanDelay] != 0xFFFF &&
      config_[kConfigPowmanDelay] != 0) {  // the old bug: taken for the alarm
    sleepState_ = SleepState::PowmanPreparing;
    sleepEventCycles_ = emulatedCycles_ + powmanPrepareCycles_;
    powmanLatched_ = false;
    return;
  }
  if (sleepState_ != SleepState::Dormant && sleepState_ != SleepState::Powman) return;  // booting
  if (sleepState_ == SleepState::Dormant &&
      emulatedCycles_ - sleepEnteredCycles_ < sleepEntryDeafCycles_) {  // still going to sleep
    deafWrites_++;
    if (sleepTrace()) std::printf("ST   (deaf: the sleep's entry)\n");
    return;
  }
  if (missWakes_ > 0) {
    missWakes_--;
    return;
  }
  wakeCount_++;
  bool powman = sleepState_ == SleepState::Powman;
  sleepState_ = powman ? SleepState::PowmanBooting : SleepState::DormantWaking;
  sleepEventCycles_ = emulatedCycles_ + (powman ? kPowmanPowerUpCycles + kPowmanBootCycles : kDormantWakeCycles);
}

void ExpansionMock::enterSleep(bool powman) {
  if (sleepTrace())
    std::printf("ST %10.0fus sleep %s\n", static_cast<double>(emulatedCycles_) * 1e6 / kCpuHz,
                powman ? "POWMAN" : "DORMANT");
  sleepCount_++;
  sleepEnteredCycles_ = emulatedCycles_;
  sleepRequested_ = false;
  awaitingFirst_ = false;
  if (powman) {
    sleepState_ = SleepState::PowmanPreparing;
    sleepEventCycles_ = emulatedCycles_ + powmanPrepareCycles_;
    powmanLatched_ = false;
    return;
  }
  sleepState_ = SleepState::Dormant;
  uint16_t delay = powmanDelay();
  sleepEventCycles_ = delay == 0xFFFF ? UINT64_MAX : emulatedCycles_ + static_cast<uint64_t>(delay) * 1300000u;
}

// MCONF POWMANDELAY as this sleep takes it: -1 (DORMANT only) while a GPOUT
// or GPPULL pin must keep its state (monitor.c, gpio_user.h).
uint16_t ExpansionMock::powmanDelay() const {
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
  if (gpio_user_holds_pins()) return 0xFFFF;
#endif
  return config_[kConfigPowmanDelay];
}

// The emulation thread, every advanceCycles() -- monitor.c's main loop's
// sleep decision and its wakes.
void ExpansionMock::stepSleep() {
  switch (sleepState_) {
    case SleepState::Awake: {
      if (!sleepOn_ || !romStagedVerified_ || commandInFlight()) return;
#ifdef PC1500_HAVE_EXPANSION_KEYWORDS
      if (gpio_user_pwm_running()) {  // GPPWM: no sleep at all, as monitor.c
        sleepRequested_ = false;
        awaitingFirst_ = false;
        return;
      }
#endif
      uint16_t wait = config_[kConfigSleepWait];
      uint64_t waitCycles = static_cast<uint64_t>(wait) * 1300u;
      if (sleepAfterHistory_ && waitCycles < kHistorySleepWaitCycles) waitCycles = kHistorySleepWaitCycles;
      bool due = sleepRequested_ && wait != 0xFFFF && emulatedCycles_ - sleepRequestedCycles_ >= waitCycles;
      bool stray = awaitingFirst_ && emulatedCycles_ - wokeCycles_ >= kStrayWakeCycles;
      if (due || stray) enterSleep(powmanDelay() == 0);
      return;
    }
    case SleepState::Dormant:
      if (emulatedCycles_ >= sleepEventCycles_) {  // POWMANDELAY's n seconds: on to POWMAN
        sleepState_ = SleepState::PowmanPreparing;
        sleepEventCycles_ = emulatedCycles_ + powmanPrepareCycles_;
        powmanLatched_ = false;
      }
      return;
    case SleepState::PowmanPreparing:
      if (emulatedCycles_ < sleepEventCycles_) return;
      if (powmanLatched_) {  // CancelPowman(): the bus back, then the wake check's READY
        powmanCancels_++;
        if (sleepTrace())
          std::printf("ST %10.0fus POWMAN cancel\n", static_cast<double>(emulatedCycles_) * 1e6 / kCpuHz);
        reopenAfterPowmanPrepare();
        sleepState_ = SleepState::DormantWaking;
        sleepEventCycles_ = emulatedCycles_ + kDormantWakeCycles;
        return;
      }
      powmanCount_++;
      sleepState_ = SleepState::Powman;
      return;
    case SleepState::Powman:
      return;
    case SleepState::DormantWaking:
    case SleepState::PowmanBooting: {
      if (emulatedCycles_ < sleepEventCycles_) return;
      bool boot = sleepState_ == SleepState::PowmanBooting;
      std::vector<uint8_t>* window = sleepWindow_ ? sleepWindow_ : cmdWindow_;
      if (window) {
        if (boot) {  // monitor_init_buffer(): the window as built
          std::fill(window->begin(), window->end(), 0);
          std::copy(windowSeed_.begin(), windowSeed_.begin() + (std::min)(windowSeed_.size(), window->size()),
                    window->begin());
        }
      }
      // The boot's AWAKE is monitor_init_buffer()'s, before anything is
      // served; DORMANT's is the wake check's WriteStatus(), which a write
      // already waiting overtakes.
      if (boot || pendingCmd_ < 0) {
        std::lock_guard<std::mutex> lock(doneMutex_);
        if (window) (*window)[sleepWindow_ ? sleepInstr_ : cmdInstr_] = kStatusAwake;
        pendingStatus_.store(kStatusAwake, std::memory_order_release);
      }
      if (boot && !coldBoot_) {
        answerFromCycles_ = emulatedCycles_ + (kPowmanLoopCycles - kPowmanBootCycles);
        simulatePowmanWake();  // the channels and the console, as the firmware's boot restores them
      }
      sleepState_ = SleepState::Awake;
      awaitingFirst_ = !coldBoot_;  // only a POWMAN wake waits for its first command (monitor.c)
      coldBoot_ = false;
      wokeCycles_ = emulatedCycles_;
      return;
    }
  }
}

uint8_t ExpansionMock::pollStatusPaced() {
  uint8_t status = pendingStatus_.load(std::memory_order_acquire);
  if (status != kStatusBusy || !workerActive_) return status;  // queued: nothing to wait on yet
  auto emulated = std::chrono::duration<double>(
      static_cast<double>(emulatedCycles_ - commandStartCycles_) / kCpuHz);
  auto until = commandStartTime_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(emulated);
  std::unique_lock<std::mutex> lock(doneMutex_);
  doneCv_.wait_until(lock, until, [&] { return pendingStatus_.load(std::memory_order_acquire) != kStatusBusy; });
  return pendingStatus_.load(std::memory_order_acquire);
}

}  // namespace pc1500
