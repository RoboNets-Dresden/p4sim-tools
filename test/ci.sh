#!/bin/bash
# The tests of CI in a Docker image of P4sim (P4sim's Dockerfile): adds this
# repository to the ns-3 of the image as contrib/p4sim-tools, builds it, fails on
# a warning, and runs test/run-tests.sh. The repository is mounted at /src:
#
#   docker run --rm -v "$PWD:/src:ro" <image of P4sim> bash /src/test/ci.sh
#
# The image has no PyYAML, which the examples need: the script installs Ubuntu's
# python3-yaml. ./ns3 configure adds p4sim-tools to the modules and the tests of
# the image and keeps its other settings, so that the build compiles only
# p4sim-tools and the programs that link all modules.
set -eu
src=${1:-/src}
cd /ns3

if ! python3 -c 'import yaml' 2> /dev/null; then
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends python3-yaml > /dev/null
fi

rm -rf contrib/p4sim-tools
mkdir contrib/p4sim-tools
tar -C "$src" --exclude=.git -cf - . | tar -C contrib/p4sim-tools -xf -

# The lists of the image with p4sim-tools; empty means all modules, which has it
with_tools() {
    case ";$1;" in
    ";;" | *";p4sim-tools;"*) echo "$1" ;;
    *) echo "$1;p4sim-tools" ;;
    esac
}
modules=$(with_tools "$(sed -n 's/^NS3_ENABLED_MODULES:STRING=//p' cmake-cache/CMakeCache.txt)")
filter=$(with_tools "$(sed -n 's/^NS3_FILTER_MODULE_EXAMPLES_AND_TESTS:STRING=//p' \
    cmake-cache/CMakeCache.txt)")
if ! ./ns3 configure ${modules:+--enable-modules="$modules"} \
    ${filter:+--filter-module-examples-and-tests="$filter"} > /tmp/configure.log 2>&1; then
    tail -n 40 /tmp/configure.log
    exit 1
fi

SECONDS=0
if ! ./ns3 build > /tmp/build.log 2>&1; then
    grep -E 'error|Error' /tmp/build.log | head -n 40
    tail -n 20 /tmp/build.log
    exit 1
fi
echo "build of p4sim-tools: $SECONDS s"
if grep 'warning:' /tmp/build.log; then
    echo "the build has warnings"
    exit 1
fi

bash contrib/p4sim-tools/test/run-tests.sh
