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

# The part of htsim that UEC connections over a fat tree need. Not built through htsim's own
# CMakeLists.txt: that compiles with -fPIE, which cannot go into a shared library on Linux, and
# leaves a link in its source directory.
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
    uec.cpp
    uec_mp.cpp
    uec_pdcses.cpp
    uecpacket.cpp
    datacenter/connection_matrix.cpp
    datacenter/fat_tree_switch.cpp
    datacenter/fat_tree_topology.cpp
    datacenter/firstfit.cpp
)
set(htsim_sources)
foreach(file ${htsim_files})
  list(APPEND htsim_sources ${htsim}/${file})
endforeach()

# An object library put inside the module's own shared library, rather than a static one linked to
# it: htsim's state is in static variables, and a static library could be linked into a second
# binary and give the process two copies.
#
# htsim needs assert() in every build type, is tested at -O3, and is not warning-free.
add_library(uet-htsim OBJECT ${htsim_sources} model/uet-network.cc)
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
