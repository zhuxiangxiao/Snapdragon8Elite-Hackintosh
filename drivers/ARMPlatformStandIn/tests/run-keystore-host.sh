#!/bin/bash
set -euo pipefail
T=$(cd "$(dirname "$0")" && pwd)
CXX=${CXX:-clang++}
OPENSSL_CFLAGS=()
OPENSSL_LDFLAGS=()
if command -v brew >/dev/null 2>&1; then
  OPENSSL_PREFIX=$(brew --prefix openssl@3 2>/dev/null || true)
  if [ -n "$OPENSSL_PREFIX" ] && [ -d "$OPENSSL_PREFIX/include" ]; then
    OPENSSL_CFLAGS=(-I "$OPENSSL_PREFIX/include")
    OPENSSL_LDFLAGS=(-L "$OPENSSL_PREFIX/lib")
  fi
fi
"$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -D__TESTING__=1 -I "$T/stubs" ${OPENSSL_CFLAGS[@]+"${OPENSSL_CFLAGS[@]}"} "$T/keystore_test.cpp" ${OPENSSL_LDFLAGS[@]+"${OPENSSL_LDFLAGS[@]}"} -lcrypto -o "$T/keystore_test"
"$T/keystore_test"
"$CXX" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -D__TESTING__=1 -I "$T/stubs" ${OPENSSL_CFLAGS[@]+"${OPENSSL_CFLAGS[@]}"} "$T/keystore_test.cpp" ${OPENSSL_LDFLAGS[@]+"${OPENSSL_LDFLAGS[@]}"} -lcrypto -o "$T/keystore_test_asan"
ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0} "$T/keystore_test_asan"
rm -rf "$T/keystore_test" "$T/keystore_test_asan" "$T/keystore_test.dSYM" "$T/keystore_test_asan.dSYM"
