# p4sim-tools: tools for P4sim experiments (README.md). An ns-3 module that sits
# next to P4sim in contrib/ and builds with the same ns-3 releases.

# The ns-3 release, as P4sim finds it (39 for ns-3.39, 99 for a development
# tree): for run.json and the ns-3 API of the tests. P4sim's own definition
# holds only in its folder.
if(NS3_VER MATCHES "^3\\.([0-9]+)")
  set(P4SIM_TOOLS_NS3_MINOR ${CMAKE_MATCH_1})
else()
  set(P4SIM_TOOLS_NS3_MINOR 99)
endif()
add_compile_definitions(P4SIM_TOOLS_NS3_MINOR=${P4SIM_TOOLS_NS3_MINOR})

# The folder of p4sim-tools, for paths that start with "tools:" (the program of
# routing) and for the tests, which read the example scenarios
add_compile_definitions(P4SIM_TOOLS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

# The runner reads scenarios as JSON with JsonCpp, which P4sim needs as well
include(FindPkgConfig)
pkg_check_modules(P4SIM_TOOLS_JSONCPP REQUIRED jsoncpp)
include_directories(${P4SIM_TOOLS_JSONCPP_INCLUDE_DIRS})

# parallel.threads of a scenario: Unison's multithreaded simulator, in an ns-3 of
# Unison configured with --enable-mtp
set(p4sim_tools_mtp_libraries)
if(NS3_MTP)
  set(p4sim_tools_mtp_libraries ${libmtp})
  add_compile_definitions(P4SIM_TOOLS_MTP)
endif()

build_lib(
  LIBNAME p4sim-tools
  SOURCE_FILES
    model/p4-int-collector.cc
    model/p4-sampler.cc
    model/p4-scenario.cc
    model/p4-traffic.cc
    model/p4-workload.cc
  HEADER_FILES
    model/p4-int-collector.h
    model/p4-sampler.h
    model/p4-scenario.h
    model/p4-traffic.h
    model/p4-workload.h
  LIBRARIES_TO_LINK
    ${libp4sim}
    ${libinternet}
    ${libapplications}
    ${p4sim_tools_mtp_libraries}
    ${P4SIM_TOOLS_JSONCPP_LIBRARIES}
  TEST_SOURCES
    test/p4sim-tools-test-suite.cc
)

# The runner: ./ns3 run "p4sim-scenario --file=<scenario.json>"
build_exec(
  EXECNAME p4sim-scenario
  SOURCE_FILES runner/p4sim-scenario.cc
  LIBRARIES_TO_LINK ${libp4sim-tools}
  EXECUTABLE_DIRECTORY_PATH ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/contrib/p4sim-tools/
)
