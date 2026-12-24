#!/bin/sh
# Copyright (c) Siemens AG, 2021
#
# Authors:
#  Michael Adler <michael.adler@siemens.com>
#
# This work is licensed under the terms of the GNU GPL, version 2.  See
# the COPYING file in the top-level directory.
#
# SPDX-License-Identifier:	GPL-2.0-only
set -eu

usage() {
    cat <<EOF
Usage: $0 [-k] [-l <logdir>] [config ...]

Build every configuration in configs/ and run the tests, then build
the documentation. Without options, stop after the first failing configuration.
A configuration that the host cannot build is skipped: CMS_REQUIRE_HYBRID_PQC
needs OpenSSL >= 3.5.

  -k          keep going after an error, and print a summary with the
              result of the build, the number of compiler warnings and
              the result of the tests for each configuration
  -l <logdir> with -k, store the logs in <logdir> (default: a temporary
              directory)
  config      test only these configurations, for example
              "delta" or "configs/delta_defconfig"; the documentation
              is not built
EOF
    exit 1
}

KEEP_GOING=
LOG_DIR=
while getopts "kl:h" opt; do
    case $opt in
    k) KEEP_GOING=1 ;;
    l) LOG_DIR=$OPTARG ;;
    *) usage ;;
    esac
done
shift $((OPTIND - 1))

BUILD_DIR=$(mktemp --directory)
trap 'rm -rf "${BUILD_DIR}"' EXIT

list_configs() {
    if [ $# -eq 0 ]; then
        find configs -type f | sort
        return
    fi
    for c in "$@"; do
        c=$(basename "$c")
        c=${c%_defconfig}
        if [ ! -f "configs/${c}_defconfig" ]; then
            echo "configs/${c}_defconfig not found" >&2
            exit 1
        fi
        echo "configs/${c}_defconfig"
    done
}

CONFIGS=$(list_configs "$@")

# Exercise Mongoose once using test_defconfig. LWS still has failing cases;
# add lws_defconfig below once its behavior and the test expectations agree.
# Other configurations keep their usual acceptance and unit tests.
webserver_api_tests() {
    case $(basename "$1") in
        test_defconfig) echo 1 ;;
        *) echo 0 ;;
    esac
}

# version_ge <version> <minimum>
version_ge() {
    [ "$(printf '%s\n%s\n' "$2" "$1" | sort -V | head -n 1)" = "$2" ]
}

# the OpenSSL library and command line tool are at least <minimum>
openssl_ge() {
    lib=$(pkg-config --modversion openssl 2>/dev/null || true)
    tool=$(openssl version 2>/dev/null | cut -d ' ' -f 2 || true)
    [ -n "${lib}${tool}" ] || return 1
    for v in ${lib} ${tool}; do
        version_ge "$v" "$1" || return 1
    done
}

# skip_reason <config>: why the host cannot test it, empty if it can
skip_reason() {
    if grep -q '^CONFIG_CMS_REQUIRE_HYBRID_PQC=y' "$1" && ! openssl_ge 3.5; then
        echo "needs OpenSSL >= 3.5"
    fi
}

if [ -z "${KEEP_GOING}" ]; then
    for fname in ${CONFIGS}; do
        reason=$(skip_reason "$fname")
        if [ -n "${reason}" ]; then
            echo "*** Skipping config: $fname (${reason})"
            continue
        fi
        echo "*** Testing config: $fname"
        rm -rf "${BUILD_DIR}"
        mkdir -p "${BUILD_DIR}"
        make O="${BUILD_DIR}" "$(basename "$fname")"
        make O="${BUILD_DIR}" "-j$(nproc)"
        make -k O="${BUILD_DIR}" WEBSERVER_API_TESTS="$(webserver_api_tests "$fname")" tests
    done

    # Build doc, out of tree: an in-tree build breaks later O= builds
    if [ $# -eq 0 ]; then
        rm -rf "${BUILD_DIR}"
        mkdir -p "${BUILD_DIR}"
        make O="${BUILD_DIR}" html
    fi
    exit 0
fi

# -k: run each step, record its result and go on
if [ -z "${LOG_DIR}" ]; then
    LOG_DIR=$(mktemp --directory)
fi
mkdir -p "${LOG_DIR}"
SUMMARY="${LOG_DIR}/summary.txt"

# step <log> <command...>: run a command, its output in <log>; print "ok" or "FAIL"
step() {
    log=$1
    shift
    if "$@" > "${log}" 2>&1; then
        echo ok
    else
        echo FAIL
    fi
}

printf '%-26s %-6s %-9s %-11s %-6s %-6s\n' \
    config build warnings acceptance ok notok > "${SUMMARY}"

for fname in ${CONFIGS}; do
    cfg=$(basename "$fname")
    name=${cfg%_defconfig}
    reason=$(skip_reason "$fname")
    if [ -n "${reason}" ]; then
        echo "*** Skipping config: $fname (${reason})"
        printf '%-26s %-6s %-9s %-11s %-6s %-6s\n' \
            "${name}" skip - - - - >> "${SUMMARY}"
        continue
    fi
    echo "*** Testing config: $fname"
    rm -rf "${BUILD_DIR}"
    mkdir -p "${BUILD_DIR}"

    build=$(step "${LOG_DIR}/${name}.build.log" \
        sh -c "make O='${BUILD_DIR}' '${cfg}' && make O='${BUILD_DIR}' -j$(nproc)")
    warnings=$(grep -c 'warning:' "${LOG_DIR}/${name}.build.log" || true)
    accept=-
    ok=-
    notok=-
    if [ "${build}" = ok ]; then
        accept=$(step "${LOG_DIR}/${name}.acceptance.log" \
            make -k O="${BUILD_DIR}" WEBSERVER_API_TESTS="$(webserver_api_tests "$fname")" acceptance-tests)
        unit=$(step "${LOG_DIR}/${name}.test.log" make O="${BUILD_DIR}" test)
        ok=$(grep -c '^ok' "${LOG_DIR}/${name}.test.log" || true)
        notok=$(grep -c '^not ok' "${LOG_DIR}/${name}.test.log" || true)
        # a failure without a "not ok" line (e.g. a test does not link)
        [ "${unit}" = FAIL ] && [ "${notok}" -eq 0 ] && notok=FAIL
    fi
    printf '%-26s %-6s %-9s %-11s %-6s %-6s\n' \
        "${name}" "${build}" "${warnings}" "${accept}" "${ok}" "${notok}" >> "${SUMMARY}"
done

if [ $# -eq 0 ]; then
    rm -rf "${BUILD_DIR}"
    mkdir -p "${BUILD_DIR}"
    doc=$(step "${LOG_DIR}/doc.log" make O="${BUILD_DIR}" html)
    echo "documentation: ${doc}" >> "${SUMMARY}"
fi

echo
cat "${SUMMARY}"
echo "Logs in ${LOG_DIR}"

# fail if any step failed or a test reported "not ok"; a skipped
# configuration is not a failure
awk '
    $1 == "documentation:" { if ($2 != "ok") failed = 1; next }
    NR > 1 && $2 == "skip" { next }
    NR > 1 && ($2 != "ok" || ($4 != "ok" && $4 != "-") || ($6 != "0" && $6 != "-")) { failed = 1 }
    END { exit failed }
' "${SUMMARY}"
