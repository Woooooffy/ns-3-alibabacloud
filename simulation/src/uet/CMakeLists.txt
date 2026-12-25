# Ultra Ethernet Transport, simulated by the UEC's uet-htsim (third_party/uet-htsim, a submodule).
set(htsim ${PROJECT_SOURCE_DIR}/third_party/uet-htsim/htsim/sim)
if(NOT EXISTS ${htsim}/uec.cpp)
  message(
    FATAL_ERROR
      "uet-htsim is missing. Run: git submodule update --init simulation/third_party/uet-htsim"
  )
endif()
if(${NS3_STATIC} OR ${NS3_MONOLIB})
  message(FATAL_ERROR "src/uet supports only ns-3's default shared-library build")
endif()

# The part of htsim that UEC connections need: its transport, queues and links. The network is put
# together in model/htsim-fabric.cc. Not built through htsim's own CMakeLists.txt: that compiles
# with -fPIE, which cannot go into a shared library on Linux, and leaves a link in its source
# directory.
set(htsim_files
    aeolusqueue.cpp
    buffer_reps.cpp
    callback_pipe.cpp
    compositequeue.cpp
    config.cpp
    ecnprioqueue.cpp
    ecnqueue.cpp
    eth_pause_packet.cpp
    eventlist.cpp
    fairpullqueue.cpp
    logfile.cpp
    loggers.cpp
    mtcp.cpp
    ndppacket.cpp # fairpullqueue.cpp's packets; macOS links without it, Linux does not
    network.cpp
    pciemodel.cpp
    pipe.cpp
    prioqueue.cpp
    queue.cpp
    queue_lossless.cpp
    queue_lossless_input.cpp
    queue_lossless_output.cpp
    randomqueue.cpp
    rng.cpp
    route.cpp
    routetable.cpp
    swift_scheduler.cpp
    switch.cpp
    tcp.cpp
    tcppacket.cpp
    trigger.cpp
    uec_mp.cpp
    uec_pdcses.cpp
    uecpacket.cpp
)
set(htsim_sources)
foreach(file ${htsim_files})
  list(APPEND htsim_sources ${htsim}/${file})
endforeach()

# Two fixes to the transport, in a copy: the submodule stays as it is. Each text must occur in
# uec.cpp, or the configure step stops.
file(READ ${htsim}/uec.cpp uec_source)
function(uec_fix where from to)
  string(FIND "${uec_source}" "${from}" found)
  if(found EQUAL -1)
    message(
      FATAL_ERROR
        "uet-htsim's uec.cpp has changed: see whether ${where} still needs its fix in src/uet/CMakeLists.txt"
    )
  endif()
  string(REPLACE "${from}" "${to}" fixed "${uec_source}")
  set(uec_source "${fixed}" PARENT_SCOPE)
endfunction()

# 1. When a packet times out, UecSrc::rtxTimerExpired queues it for retransmission, which may send it
# at once, and then asks the NIC for a port to send it on. With one port the NIC is busy by then. With
# several it can offer an idle one, and sendRtxPacket aborts because nothing is queued any more. The
# added condition is false only there, so no run that worked before changes.
uec_fix(
  UecSrc::rtxTimerExpired
  "bool bytes_sent = sendRtxPacket(*route);"
  "bool bytes_sent = !_rtx_queue.empty() && sendRtxPacket(*route);"
)

# 2. UecSrc::processNack times a NACK against the send record of its PSN. A NACK, unlike an ACK, does
# not say which copy it answers, and once the PSN was resent the record is the newest copy's: a NACK
# for an older copy arriving just after a resend gives an RTT near 0. update_base_rtt then lowers the
# base RTT, and the BDP with it, to 0, and fulfill_adjustment fails its assert(_bdp > 0) (pod256
# OptCCL AllToAll at 1-16 KB, 2026-12-24: samples of 0-642 ps on PSNs resent 68-76 times). As
# processAck does with validateSendTs, a NACK's RTT is used, for the base RTT and for the delay, only
# if its PSN was sent once.
uec_fix(
  UecSrc::processNack
  [=[if (update_base_rtt_on_nack) {
        update_base_rtt(raw_rtt);]=]
  [=[auto nack_rtx = _rtx_times.find(seqno);
    bool nack_ts_valid = nack_rtx != _rtx_times.end() && nack_rtx->second == 0;
    if (update_base_rtt_on_nack && nack_ts_valid) {
        update_base_rtt(raw_rtt);]=]
)
uec_fix(
  UecSrc::processNack
  [=[if(raw_rtt >= _base_rtt) {
        update_delay(raw_rtt, false, true);]=]
  [=[if(nack_ts_valid && raw_rtt >= _base_rtt) {
        update_delay(raw_rtt, false, true);]=]
)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/uec.cpp.new "${uec_source}")
configure_file(
  ${CMAKE_CURRENT_BINARY_DIR}/uec.cpp.new ${CMAKE_CURRENT_BINARY_DIR}/uec.cpp COPYONLY
)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${htsim}/uec.cpp)
list(APPEND htsim_sources ${CMAKE_CURRENT_BINARY_DIR}/uec.cpp)

# An object library put inside the module's own shared library, rather than a static one linked to
# it: htsim's state is in static variables, and a static library could be linked into a second
# binary and give the process two copies.
#
# htsim needs assert() in every build type, is tested at -O3, and is not warning-free.
add_library(
  uet-htsim OBJECT ${htsim_sources} model/uet-network.cc model/htsim-fabric.cc
)
target_include_directories(uet-htsim PRIVATE ${htsim} ${htsim}/datacenter)
target_compile_options(uet-htsim PRIVATE -O3 -UNDEBUG -w)
set_target_properties(
  uet-htsim PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_STANDARD 17
                       CXX_STANDARD_REQUIRED ON
)

build_lib(
  LIBNAME uet
  SOURCE_FILES model/uet-fabric.cc
  HEADER_FILES model/uet-fabric.h
               model/uet-network.h
  LIBRARIES_TO_LINK ${libcore}
)
target_sources(${libuet} PRIVATE $<TARGET_OBJECTS:uet-htsim>)
