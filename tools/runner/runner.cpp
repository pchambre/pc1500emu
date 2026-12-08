// Copyright (c) 2026 Paul Chambre. Licensed under the Apache License,
// Version 2.0 -- see LICENSE.
//
// pc1500runner: runs a machine-code program headlessly and checks what it
// does -- boots ROM1, loads a .bin, CALLs it from BASIC, plays a key
// script, and reads the LCD back as text. Made for testing C programs
// built with the LH5801 SDCC port (sdcc-pc1500's support/regression-lh5801
// runs its tests through it), but nothing in it is specific to them.
//
// usage: pc1500runner <rom> <bin> <load hex> [options] [script...]
//   <bin> "-": nothing loaded or CALLed -- the script does it all (with
//                  --sd, SDLOAD M, say)
//   --ram0000 N    bytes of RAM at 0000H (e.g. 16384)
//   --ramext N     bytes of extension RAM at 4800H (e.g. 8192, 10240)
//   --call ADDR    CALL address (default: the load address)
//   --new ADDR     type NEW &ADDR first, reserving the program's RAM
//   --banked NAME  a banked module at 0000H: CE-163, CE-1638 or CE-163F
//   --pc1500a      a PC-1500A (6K at 4000H, its own RAM at 7C00H, a CE
//                  device's switch at 6800H); a PC-1501 is the same
//   --card         the internal expansion card: BANK 0-4 at 0000H (with
//                  --expansion; --ramext 10240 as the card fills 4800H too)
//   --expansion FILE  the expansion module's ROM (rom_8800.bin) at 8800H,
//                  its MCU the emulator's mock, as the emulator loads it
//   --sd DIR       the expansion module's SD card: a host directory
//   --mconf NAME=V the module's MCU setting NAME (MCONF's: BLKBD, BLDISP,
//                  HISTORY, SLEEPWAIT...) set to V (repeatable; -1 as
//                  MCONF takes it). The module is then in from reset, so
//                  its boot code runs as at power-on -- BLKBD's keyboard
//                  driver is armed only there
//   --link NAME    BLCON "NAME" before the CALL: the mock's peer linked
//                  (the Screen pane needs a link)
//   --bank N:FILE:ADDR  load FILE into bank N at ADDR (hex) before the
//                  CALL (repeatable), the banked module's or the card's;
//                  bank 0 is put back after, with the bank number where
//                  the vendor's switcher keeps it (00D4H on a CE-1638,
//                  00E2H on a CE-163F), as its format leaves it
//   --map FILE     an sdld .map: lets addresses below name symbols
//   -f FILE        read more script tokens from FILE (whitespace-separated,
//                  # to end of line is a comment)
//   -q             only print failures and the final line
//
// script tokens, run in order after the CALL:
//   t:TEXT        type TEXT, one key every 250 ms (a person's pace -- the
//                 ROM's key wait drops a key that follows another too closely)
//   k:NAME        tap ENT CL UP DOWN LEFT RIGHT SPACE SHIFT DEF SML OFF MODE,
//                 or a character; then 250 ms
//   w:MS          run MS milliseconds
//   s             print the screen
//   b:TEXT        type TEXT on the module's Bluetooth keyboard (the
//                 firmware's key sequencer, in the mock): '_' a space;
//                 b:ENT ENTER, b:BREAK its ON; then 250 ms
//   m             print the Screen pane's records since the last m or M
//   M:KIND:TEXT   run (at most 2 s) until a record since the last m or M
//                 is of KIND (L line, O output, E the line being typed --
//                 M:E:3:TEXT also checks its cursor column -- or * any)
//                 and contains TEXT; fails if none
//   u:TEXT:MS     run until the screen contains TEXT, at most MS; fails on
//                 timeout
//   a:TEXT:MS:KEY tap KEY (a name as for k:, or a character) every 500 ms
//                 until the screen contains TEXT, at most MS; fails on timeout
//   e:TEXT        fail unless the screen contains TEXT now
//                 (in u:/e: TEXT, '_' stands for a space)
//   r:ADDR:N      print N bytes from ADDR
//   p:ADDR:TEXT   write TEXT's bytes at ADDR (p:ADDR:=HEX writes hex bytes)
//   x:ADDR:HEX    fail unless the bytes at ADDR are HEX (e.g. x:_w:0000019A)
// ADDR: terms joined by '+': a hex number, a map symbol (_name), or
// [ADDR] -- the byte at ADDR (so _deck+[_b]+1 is the card after deck[b]).
//
// Exit status: 0 if every check passed, 1 if one failed, 2 on bad usage.
// The LCD is read with the ROM's own font, learned at startup from BASIC
// PRINTs, and the C library's ' [ ]; a character drawn inverted reads as
// its lowercase, an unrecognized cell as '~'.
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "bus.h"
#include "keyboard.h"
#include "lcd.h"
#include "lh5801.h"
#include "text_loader.h"

using pc1500::Key;

namespace {

// Must match src/host/main.cpp's timing constants -- see
// tests/basic_load_roundtrip_test.cpp's identical copy.
constexpr int kCyclesPerSecond = 1300000;
constexpr int kCyclesPerFrame = kCyclesPerSecond / 60;
constexpr int kCyclesPerTimerTick = 8;
constexpr int kKeyPaceMs = 250;

struct Machine {
  pc1500::Keyboard keyboard;
  pc1500::Bus bus{keyboard};
  lh5801::CPU cpu{bus};
  int sinceTick = 0;
  long long cycles = 0;

  void step(long n) {
    for (long i = 0; i < n;) {
      int c = cpu.step();
      int used = c > 0 ? c : 1;
      i += used;
      cycles += used;
      sinceTick += used;
      bus.advanceCycles(used);
      while (sinceTick >= kCyclesPerTimerTick) {
        cpu.tickTimer();
        sinceTick -= kCyclesPerTimerTick;
      }
    }
  }
  void ms(long n) { step(n * (kCyclesPerSecond / 1000)); }
  void run(const std::deque<pc1500::basic::QueuedKeyAction>& actions) {
    for (const auto& a : actions) {
      bus.setKeyState(a.key, a.pressed);
      step(static_cast<long>(a.framesToWait) * kCyclesPerFrame);
    }
  }
  void tap(Key k) {
    run({{k, true, pc1500::basic::kTapFrames}, {k, false, pc1500::basic::kIdleFrames}});
  }
  bool type(const std::string& s) {
    bool ok = true;
    for (char c : s) {
      std::deque<pc1500::basic::QueuedKeyAction> a;
      if (!pc1500::basic::charToTapActions(c, &a)) ok = false;
      run(a);
    }
    return ok;
  }
  double seconds() const { return cycles / static_cast<double>(kCyclesPerSecond); }
};

std::vector<uint8_t> readFile(const char* path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// --- the screen, read with the ROM's own font -----------------------------

pc1500::Lcd lcd;
std::map<uint64_t, char> glyphs;

uint64_t cellAt(Machine& m, int cell) {
  uint64_t g = 0;
  for (int c = 0; c < 5; c++)
    g = (g << 8) | lcd.columnBits(cell * 6 + c, true, [&](uint16_t a) { return m.bus.readME0(a); });
  return g;
}

uint64_t inverted(uint64_t g) {
  uint64_t r = 0;
  for (int c = 0; c < 5; c++) r |= static_cast<uint64_t>(~(g >> (8 * c)) & 0x7F) << (8 * c);
  return r;
}

std::string screen(Machine& m) {
  std::string out;
  for (int i = 0; i < 26; i++) {
    uint64_t g = cellAt(m, i);
    auto it = glyphs.find(g);
    if (it != glyphs.end()) {
      out += it->second;
    } else if ((it = glyphs.find(inverted(g))) != glyphs.end()) {
      out += it->second == ' ' ? '_' : static_cast<char>(std::tolower(it->second));
    } else {
      out += '~';
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

void learnPrinted(Machine& m, const std::string& chars, bool lowercase) {
  m.tap(Key::Cl);
  std::deque<pc1500::basic::QueuedKeyAction> a;
  pc1500::basic::SmlAwareTyper typer(m.bus);
  for (char c : "PRINT \"" + chars + "\"") typer.typeChar(c, &a);
  typer.setActive(false, &a);
  m.run(a);
  m.tap(Key::Ent);
  m.ms(300);
  for (size_t i = 0; i < chars.size(); i++) glyphs[cellAt(m, static_cast<int>(i))] = chars[i];
  (void)lowercase;
}

void learnFont(Machine& m) {
  learnPrinted(m, "ABCDEFGHIJKLMNOPQRSTUVWXYZ", false);
  learnPrinted(m, "0123456789 .,;:!?+-*/=<>()", false);
  learnPrinted(m, "#$%&@^", false);
  learnPrinted(m, "abcdefghijklmnopqrstuvwxyz", true);
  // ROM1's font has no ', [ or ]: the LH5801 C library draws its own
  // (sdcc-pc1500 device/lib/lh5801/lcd_draw.asm), five columns, bit 0 top
  auto shape = [](std::initializer_list<uint8_t> cols) {
    uint64_t g = 0;
    for (uint8_t c : cols) g = (g << 8) | c;
    return g;
  };
  glyphs[shape({0x00, 0x0B, 0x07, 0x00, 0x00})] = '\'';
  glyphs[shape({0x00, 0x7F, 0x41, 0x41, 0x00})] = '[';
  glyphs[shape({0x00, 0x41, 0x41, 0x7F, 0x00})] = ']';
  m.tap(Key::Cl);
  m.ms(100);
}

// --- addresses ---------------------------------------------------------------

std::map<std::string, unsigned> symbols;

void loadMap(const char* path) {
  std::ifstream f(path);
  std::string line;
  while (std::getline(f, line)) {
    std::istringstream is(line);
    std::string addr, name;
    if (!(is >> addr >> name) || name.empty() || name[0] != '_' || addr.size() != 8) continue;
    bool hex = true;
    for (char c : addr) hex = hex && std::isxdigit(static_cast<unsigned char>(c));
    if (hex) symbols[name] = std::stoul(addr, nullptr, 16) & 0xFFFF;
  }
}

bool evalAddr(Machine& m, const std::string& s, unsigned* out);

bool evalTerm(Machine& m, const std::string& t, unsigned* out) {
  if (t.empty()) return false;
  if (t.front() == '[' && t.back() == ']') {
    unsigned a;
    if (!evalAddr(m, t.substr(1, t.size() - 2), &a)) return false;
    *out = m.bus.readME0(static_cast<uint16_t>(a));
    return true;
  }
  if (t[0] == '_') {
    auto it = symbols.find(t);
    if (it == symbols.end()) return false;
    *out = it->second;
    return true;
  }
  char* end = nullptr;
  *out = static_cast<unsigned>(std::strtoul(t.c_str(), &end, 16));
  return end && *end == 0;
}

// Terms joined by '+' (brackets nest, so split only at depth 0).
bool evalAddr(Machine& m, const std::string& s, unsigned* out) {
  unsigned sum = 0;
  int depth = 0;
  size_t start = 0;
  for (size_t i = 0; i <= s.size(); i++) {
    if (i < s.size() && s[i] == '[') depth++;
    if (i < s.size() && s[i] == ']') depth--;
    if (i == s.size() || (s[i] == '+' && depth == 0)) {
      unsigned v;
      if (!evalTerm(m, s.substr(start, i - start), &v)) return false;
      sum += v;
      start = i + 1;
    }
  }
  *out = sum & 0xFFFF;
  return true;
}

// Script tokens can't contain spaces, so '_' in u:/e: text stands for one.
std::string spaces(std::string s) {
  for (char& c : s)
    if (c == '_') c = ' ';
  return s;
}

// "ADDR:REST" where ADDR may itself contain ':'-free brackets.
bool splitAddr(const std::string& arg, std::string* addr, std::string* rest) {
  size_t c = arg.find(':');
  if (c == std::string::npos) return false;
  *addr = arg.substr(0, c);
  *rest = arg.substr(c + 1);
  return true;
}

// The Screen pane's DISPLAY records (RP2350/screen.h), as the mock's peer
// took them: kind, then the text -- for SCREEN_EDIT, the cursor first.
struct ScreenRecord {
  int kind;
  int cursor;
  std::string text;
};

std::vector<ScreenRecord> screenRecords(Machine& m) {
  std::vector<ScreenRecord> out;
  for (const auto& p : m.bus.expansionMock().bleDisplay())
    for (size_t at = 0; at + 2 <= p.size() && at + 2 + p[at + 1] <= p.size(); at += 2u + p[at + 1]) {
      ScreenRecord r{p[at], -1, std::string(p.begin() + static_cast<long>(at) + 2,
                                            p.begin() + static_cast<long>(at) + 2 + p[at + 1])};
      if (r.kind == 3 && !r.text.empty()) {
        r.cursor = static_cast<int8_t>(r.text[0]);
        r.text.erase(0, 1);
      }
      out.push_back(r);
    }
  return out;
}

const char* kindName(int kind) {
  static const char* names[] = {"?", "LINE", "OUTPUT", "EDIT", "CLEAR", "STATUS", "GAME"};
  return kind >= 0 && kind <= 6 ? names[kind] : "?";
}

std::string printable(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c >= 0x20 && c < 0x7F) {
      out += c;
    } else {
      char hex[8];
      std::snprintf(hex, sizeof hex, "\\x%02X", static_cast<uint8_t>(c));
      out += hex;
    }
  }
  return out;
}

const std::map<std::string, int> kMconfIds = {
    {"LED", 0},        {"SLEEPWAIT", 1}, {"LOGSIZE", 2},     {"LOGINFO", 3},   {"LOGGEN", 4},
    {"AUTOSTAGE", 6},  {"BLKBD", 7},     {"POWMANDELAY", 8}, {"KBDLAYOUT", 9}, {"HISTORY", 10},
    {"BRIDGEINT", 11}, {"TIMESYNC", 12}, {"BLDISP", 13},     {"BLDEBUG", 14}};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr,
                 "usage: pc1500runner <rom> <bin> <load hex> [--ram0000 N] [--ramext N] [--call ADDR]\n"
                 "                    [--new ADDR] [--map FILE] [-f FILE] [-q] [script...]\n");
    return 2;
  }
  std::vector<uint8_t> rom = readFile(argv[1]);
  const bool noBin = std::string(argv[2]) == "-";
  std::vector<uint8_t> bin = noBin ? std::vector<uint8_t>{} : readFile(argv[2]);
  unsigned load = std::stoul(argv[3], nullptr, 16);
  unsigned call = load;
  size_t ram0000 = 0, ramext = 0;
  std::string reserve;
  std::string banked;
  std::string expansion;
  std::string sdDir;
  bool card = false;
  bool pc1500a = false;
  std::vector<std::pair<int, uint16_t>> mconf;
  std::string link;
  std::vector<std::string> bankLoads;
  bool quiet = false;
  std::vector<std::string> script;

  for (int i = 4; i < argc; i++) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s needs a value\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--ram0000") ram0000 = std::stoul(next());
    else if (a == "--ramext") ramext = std::stoul(next());
    else if (a == "--call") call = std::stoul(next(), nullptr, 16);
    else if (a == "--new") reserve = next();
    else if (a == "--banked") banked = next();
    else if (a == "--card") card = true;
    else if (a == "--pc1500a") pc1500a = true;
    else if (a == "--expansion") expansion = next();
    else if (a == "--sd") sdDir = next();
    else if (a == "--bank") bankLoads.push_back(next());
    else if (a == "--mconf") {
      std::string v = next();
      size_t eq = v.find('=');
      auto it = eq == std::string::npos ? kMconfIds.end() : kMconfIds.find(v.substr(0, eq));
      if (it == kMconfIds.end()) {
        std::fprintf(stderr, "--mconf NAME=V, NAME one of MCONF's settings, not %s\n", v.c_str());
        return 2;
      }
      mconf.push_back({it->second, static_cast<uint16_t>(std::stol(v.substr(eq + 1)))});
    } else if (a == "--link") link = next();
    else if (a == "--map") loadMap(next().c_str());
    else if (a == "-q") quiet = true;
    else if (a == "-f") {
      std::ifstream f(next());
      std::string line;
      while (std::getline(f, line)) {
        line = line.substr(0, line.find('#'));
        std::istringstream is(line);
        std::string tok;
        while (is >> tok) script.push_back(tok);
      }
    } else {
      script.push_back(a);
    }
  }
  if (rom.empty() || (bin.empty() && !noBin)) {
    std::fprintf(stderr, "can't read %s\n", rom.empty() ? argv[1] : argv[2]);
    return 2;
  }

  Machine m;
  m.bus.ioPort().useManualRtcClock();
  m.bus.loadME0(0xC000, rom.data(), rom.size());
  if (ram0000) m.bus.setExtRam0000Size(ram0000);
  if (ramext) m.bus.setExtRamExtSize(ramext);
  if (!banked.empty()) {
    auto module = pc1500::Bus::bankedModuleFromName(banked);
    if (module == pc1500::Bus::BankedModule::None) {
      std::fprintf(stderr, "--banked: CE-163, CE-1638 or CE-163F, not %s\n", banked.c_str());
      return 2;
    }
    m.bus.setBankedModule(module);
  }
  if (pc1500a) m.bus.setMachineVariant(pc1500::Bus::MachineVariant::PC1500A);
  if (card) m.bus.setInternalCard(true);
  if (!mconf.empty() && expansion.empty()) {
    std::fprintf(stderr, "--mconf needs --expansion\n");
    return 2;
  }
  auto loadModule = [&]() {
    std::vector<uint8_t> expRom = readFile(expansion.c_str());
    if (expRom.empty()) {
      std::fprintf(stderr, "can't read %s\n", expansion.c_str());
      std::exit(2);
    }
    m.bus.loadExpansionModule(0, expRom.data(), expRom.size(), 0x8800, false, false, 0x8000, 0x800, 0x87FF);
    if (!sdDir.empty()) m.bus.expansionMock().setRootDir(sdDir);
    for (const auto& [id, value] : mconf) m.bus.expansionMock().setConfigValue(id, value);
  };
  if (!mconf.empty()) loadModule();  // in from reset: its boot code runs
  m.cpu.reset();
  while (!m.cpu.halted() && m.cycles < 20'000'000) m.step(1);
  m.step(4'000'000);
  if (!expansion.empty() && mconf.empty()) loadModule();
  m.tap(Key::Cl);
  m.type("NEW0");  // the cold-boot state, cleared as on a real machine
  m.tap(Key::Ent);
  m.ms(300);
  learnFont(m);
  if (!link.empty()) {
    m.tap(Key::Cl);
    m.type("BLCON \"" + link + "\"");
    m.tap(Key::Ent);
    m.ms(1500);
    m.tap(Key::Ent);
    m.ms(300);
  }
  if (!reserve.empty()) {
    m.tap(Key::Cl);
    m.type("NEW &" + reserve);
    m.tap(Key::Ent);
    m.ms(500);
  }
  if (!quiet)
    std::printf("[%zu glyphs; BASIC from %04X]\n", glyphs.size(), pc1500::basic::basicProgramStart(m.bus));
  if (!noBin) m.bus.loadME0(static_cast<uint16_t>(load), bin.data(), bin.size());
  if (!bankLoads.empty()) {
    const uint16_t port = m.bus.machineVariant() == pc1500::Bus::MachineVariant::PC1500A ? 0x6800 : 0x5800;
    for (const std::string& spec : bankLoads) {
      size_t c1 = spec.find(':'), c2 = spec.rfind(':');
      if (c1 == std::string::npos || c2 == c1) {
        std::fprintf(stderr, "--bank N:FILE:ADDR, not %s\n", spec.c_str());
        return 2;
      }
      unsigned bank = std::stoul(spec.substr(0, c1));
      std::vector<uint8_t> image = readFile(spec.substr(c1 + 1, c2 - c1 - 1).c_str());
      unsigned at = std::stoul(spec.substr(c2 + 1), nullptr, 16);
      if (image.empty()) {
        std::fprintf(stderr, "can't read %s\n", spec.c_str());
        return 2;
      }
      if (card)
        m.bus.expansionMock().setCardV(static_cast<uint8_t>(pc1500::ExpansionMock::cardVForBank(bank)));
      else
        m.bus.writeME0(static_cast<uint16_t>(port + bank), 0);
      for (size_t i = 0; i < image.size(); i++) m.bus.writeME0(static_cast<uint16_t>(at + i), image[i]);
    }
    if (card)
      m.bus.expansionMock().setCardV(0);
    else
      m.bus.writeME0(port, 0);
    if (m.bus.bankedModule() == pc1500::Bus::BankedModule::Ce1638) m.bus.writeME0(0x00D4, 0);
    if (m.bus.bankedModule() == pc1500::Bus::BankedModule::Ce163F) m.bus.writeME0(0x00E2, 0);
  }
  if (!noBin) {
    char callText[32];
    std::snprintf(callText, sizeof callText, "CALL &%04X", call);
    m.type(callText);
    m.tap(Key::Ent);
  }

  static const std::map<std::string, Key> names = {
      {"ENT", Key::Ent},   {"CL", Key::Cl},       {"UP", Key::Up},       {"DOWN", Key::Down},
      {"LEFT", Key::Left}, {"RIGHT", Key::Right}, {"SPACE", Key::Space}, {"SHIFT", Key::Shift},
      {"DEF", Key::Def},   {"SML", Key::Sml},     {"OFF", Key::Off},     {"MODE", Key::Mode}};
  size_t screenSeen = 0;  // the pane's records m/M have gone past
  int failures = 0;
  auto fail = [&](const std::string& tok, const std::string& why) {
    std::printf("%8.2fs FAIL %s: %s |%s|\n", m.seconds(), tok.c_str(), why.c_str(), screen(m).c_str());
    failures++;
  };

  for (const std::string& tok : script) {
    std::string arg = tok.size() > 2 ? tok.substr(2) : "";
    if (tok.rfind("t:", 0) == 0) {
      for (char c : arg) {
        if (!m.type(std::string(1, c))) fail(tok, std::string("no key for '") + c + "'");
        m.ms(kKeyPaceMs);
      }
    } else if (tok.rfind("k:", 0) == 0) {
      auto it = names.find(arg);
      if (it != names.end()) m.tap(it->second);
      else if (!m.type(arg)) fail(tok, "no such key");
      m.ms(kKeyPaceMs);
    } else if (tok.rfind("w:", 0) == 0) {
      m.ms(std::stol(arg));
    } else if (tok.rfind("b:", 0) == 0) {
      pc1500::ExpansionMock& mock = m.bus.expansionMock();
      bool ok = true;
      if (arg == "ENT")
        ok = mock.kbdChar('\r');
      else if (arg == "BREAK")
        mock.kbdBreak();
      else
        for (char c : spaces(arg)) ok = mock.kbdChar(c) && ok;
      if (!ok) fail(tok, "no Bluetooth key for it (or no keyboard in the mock)");
      for (int t = 0; t < 5000 && mock.kbdBusy(); t += 10) m.ms(10);
      m.ms(kKeyPaceMs);
    } else if (tok == "m") {
      auto recs = screenRecords(m);
      for (; screenSeen < recs.size(); screenSeen++) {
        const ScreenRecord& r = recs[screenSeen];
        if (r.kind == 3)
          std::printf("%8.2fs [pane] %s %d \"%s\"\n", m.seconds(), kindName(r.kind), r.cursor,
                      printable(r.text).c_str());
        else
          std::printf("%8.2fs [pane] %s \"%s\"\n", m.seconds(), kindName(r.kind), printable(r.text).c_str());
      }
    } else if (tok.rfind("M:", 0) == 0) {
      // M:KIND:TEXT, or M:E:CURSOR:TEXT
      size_t c = arg.find(':');
      std::string kind = arg.substr(0, c), rest = c == std::string::npos ? "" : arg.substr(c + 1);
      int cursor = -2;
      if (kind == "E" && rest.find(':') != std::string::npos && std::isdigit(static_cast<unsigned char>(rest[0]))) {
        cursor = std::stoi(rest.substr(0, rest.find(':')));
        rest = rest.substr(rest.find(':') + 1);
      }
      std::string text = spaces(rest);
      const int want = kind == "L" ? 1 : kind == "O" ? 2 : kind == "E" ? 3 : 0;
      bool found = false;
      for (long t = 0; t <= 2000 && !found; t += 10) {
        auto recs = screenRecords(m);
        for (size_t i = screenSeen; i < recs.size() && !found; i++)
          if ((!want || recs[i].kind == want) && recs[i].text.find(text) != std::string::npos &&
              (cursor == -2 || recs[i].cursor == cursor)) {
            found = true;
            screenSeen = i + 1;
          }
        if (!found) m.ms(10);
      }
      if (!found) {
        auto recs = screenRecords(m);
        for (size_t i = screenSeen; i < recs.size(); i++)
          std::printf("    [pane] %s %d \"%s\"\n", kindName(recs[i].kind), recs[i].cursor,
                      printable(recs[i].text).c_str());
        fail(tok, "no such Screen pane record");
      } else if (!quiet) {
        std::printf("%8.2fs [pane] found %s\n", m.seconds(), tok.c_str());
      }
    } else if (tok == "s") {
      std::printf("%8.2fs |%s|\n", m.seconds(), screen(m).c_str());
    } else if (tok.rfind("u:", 0) == 0) {
      size_t c = arg.rfind(':');
      std::string text = spaces(arg.substr(0, c));
      long maxMs = std::stol(arg.substr(c + 1)), t = 0;
      while (t < maxMs && screen(m).find(text) == std::string::npos) {
        m.ms(20);
        t += 20;
      }
      if (t >= maxMs && screen(m).find(text) == std::string::npos) fail(tok, "timed out");
      else if (!quiet) std::printf("%8.2fs |%s|\n", m.seconds(), screen(m).c_str());
    } else if (tok.rfind("a:", 0) == 0) {
      // a:TEXT:MS:KEY -- tap KEY every half second until TEXT shows (or MS)
      size_t c2 = arg.rfind(':');
      size_t c1 = arg.rfind(':', c2 - 1);
      std::string text = spaces(arg.substr(0, c1));
      long maxMs = std::stol(arg.substr(c1 + 1, c2 - c1 - 1)), t = 0;
      std::string key = arg.substr(c2 + 1);
      auto it = names.find(key);
      while (t < maxMs && screen(m).find(text) == std::string::npos) {
        if (it != names.end()) m.tap(it->second);
        else m.type(key);
        m.ms(500);
        t += 500;
      }
      if (screen(m).find(text) == std::string::npos) fail(tok, "timed out");
    } else if (tok.rfind("e:", 0) == 0) {
      if (screen(m).find(spaces(arg)) == std::string::npos) fail(tok, "not on screen");
    } else if (tok.rfind("r:", 0) == 0 || tok.rfind("p:", 0) == 0 || tok.rfind("x:", 0) == 0) {
      std::string where, rest;
      unsigned addr;
      if (!splitAddr(arg, &where, &rest) || !evalAddr(m, where, &addr)) {
        fail(tok, "bad address");
        continue;
      }
      if (tok[0] == 'r') {
        std::printf("[%04X]", addr);
        for (int k = 0; k < std::stoi(rest); k++)
          std::printf(" %02X", m.bus.readME0(static_cast<uint16_t>(addr + k)));
        std::printf("\n");
      } else if (tok[0] == 'p' && !rest.empty() && rest[0] == '=') {
        for (size_t k = 1; k + 1 < rest.size(); k += 2)
          m.bus.writeME0(static_cast<uint16_t>(addr + (k - 1) / 2),
                         static_cast<uint8_t>(std::stoul(rest.substr(k, 2), nullptr, 16)));
      } else if (tok[0] == 'p') {
        for (size_t k = 0; k < rest.size(); k++)
          m.bus.writeME0(static_cast<uint16_t>(addr + k), static_cast<uint8_t>(rest[k]));
      } else {
        std::string have;
        char hex[3];
        for (size_t k = 0; k < rest.size() / 2; k++) {
          std::snprintf(hex, sizeof hex, "%02X", m.bus.readME0(static_cast<uint16_t>(addr + k)));
          have += hex;
        }
        std::string want = rest;
        for (char& ch : want) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        if (have != want) fail(tok, "memory is " + have);
      }
    } else {
      fail(tok, "unknown script token");
    }
  }

  std::printf("%s: %d failure(s), %.2fs, PC=%04X\n", failures ? "FAIL" : "PASS", failures, m.seconds(),
              m.cpu.p());
  return failures ? 1 : 0;
}
