add_library(pc1500bus STATIC
  bus.cpp
  expansion_mock.cpp
  ble_link_core.cpp  # the PC-1500 Link protocol over a host Transport (2026-09-28)
  plot_paper.cpp     # what PLOT frames drew: the CE-150 stand-in's paper (2026-09-30)
  ssh_mock.cpp       # the SSH keyword's session, over a host socket (2026-10-07)
  history_mock.cpp   # BASIC's command history (2026-10-07)
)
target_include_directories(pc1500bus PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# std::thread: the mock's command worker, the BLE core's server thread
find_package(Threads REQUIRED)
target_link_libraries(pc1500bus PUBLIC lh5801cpu pc1500keyboard Threads::Threads)
if(WIN32)
  target_link_libraries(pc1500bus PRIVATE crypt32)  # DPAPI: the Link's pairing file
  target_link_libraries(pc1500bus PRIVATE ws2_32 iphlpapi)   # SSH's socket, WFPING's echo (ssh_mock.cpp)
endif()

# The expansion board's keyword executor (2026-09-25) is portable C in the
# PC1500-PSOC5 repo's RP2350/keywords.c -- the mock compiles that same file
# rather than a copy, so the keyword tests exercise the real parser. Point
# PC1500_EXPANSION_FIRMWARE_DIR at that directory; without it the mock
# answers EXP_COMMAND_KEYWORD with NOT_IMPLEMENTED (every keyword of the
# current expansion ROM then raises ERROR 1).
set(PC1500_EXPANSION_FIRMWARE_DIR
    "C:/Users/paulc/Documents/PSoC Creator/PC1500-PSOC5/RP2350"
    CACHE PATH "PC1500-PSOC5 RP2350 firmware directory (keywords.c, pc_exp.h)")
if(EXISTS "${PC1500_EXPANSION_FIRMWARE_DIR}/keywords.c")
  target_sources(pc1500bus PRIVATE
    "${PC1500_EXPANSION_FIRMWARE_DIR}/keywords.c"
    # the CE-150 stand-in's geometry and lettering (2026-09-30)
    "${PC1500_EXPANSION_FIRMWARE_DIR}/plotter.c"
    # a BASIC program's CE-150 codes, as it's saved and loaded (2026-10-01)
    "${PC1500_EXPANSION_FIRMWARE_DIR}/basic_xlate.c"
    # program files in the CE-158's format (2026-12-30)
    "${PC1500_EXPANSION_FIRMWARE_DIR}/ce158_file.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/plot_text.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/hershey_simplex.c"
    # the external keyboard's key sequencer (2026-10-04)
    "${PC1500_EXPANSION_FIRMWARE_DIR}/kbd_seq.c"
    # the Link's pairing and sealed frames (2026-10-03, BLE_PROTOCOL.md sec.7)
    "${PC1500_EXPANSION_FIRMWARE_DIR}/link_secure.c"
    # SSH (2026-10-07): the protocol, the terminal, the keys
    "${PC1500_EXPANSION_FIRMWARE_DIR}/ssh_client.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/ssh_term.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/ssh_keys.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/sha256.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/cmd_history.c"
    # HELP (2026-11-10): a line per keyword, in TERM
    "${PC1500_EXPANSION_FIRMWARE_DIR}/help.c"
    # ZIP/1500's console (2026-10-29, EXP_COMMAND_ZTERM)
    "${PC1500_EXPANSION_FIRMWARE_DIR}/zterm.c"
    # the Screen pane (2026-11-03, MCONF BLDISP): BASIC's buffers, SHOW, ZIP
    "${PC1500_EXPANSION_FIRMWARE_DIR}/screen.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/basic_detok.c"
    # the FL store (2026-11-02): FLSET/FLGET/FLRM/FLLS/FLDF, EXP_COMMAND_FL_*
    "${PC1500_EXPANSION_FIRMWARE_DIR}/fl_store.c"
    # the GP* keywords' spare GPIOs (2026-12-09), over the mock's simulated pins
    "${PC1500_EXPANSION_FIRMWARE_DIR}/gpio_user.c"
    # ECUPDATE's update file (2026-11-19)
    "${PC1500_EXPANSION_FIRMWARE_DIR}/fw_update.c"
    # the clock's time zones (2026-10-08): MCONF TZ, WFCON's SNTP time
    "${PC1500_EXPANSION_FIRMWARE_DIR}/time_zone.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/tz_table.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/third_party/monocypher/monocypher.c"
    "${PC1500_EXPANSION_FIRMWARE_DIR}/third_party/monocypher/monocypher-ed25519.c")
  target_include_directories(pc1500bus PRIVATE "${PC1500_EXPANSION_FIRMWARE_DIR}")
  target_compile_definitions(pc1500bus PRIVATE PC1500_HAVE_EXPANSION_KEYWORDS=1)
else()
  message(WARNING "keywords.c not found in PC1500_EXPANSION_FIRMWARE_DIR "
                  "(${PC1500_EXPANSION_FIRMWARE_DIR}) -- expansion keywords will not work")
endif()
