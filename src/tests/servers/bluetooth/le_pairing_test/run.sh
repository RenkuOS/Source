#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Host test of the LE pairing cryptography of bluetooth_server (LE Secure
# Connections f4, f5, f6, g2, P-256 ECDH and AES-CMAC; legacy c1, s1 and ah)
# against the Bluetooth Core specification's sample data
# (le_sc_crypto_test.cpp), of the SMP initiator against a simulated
# responder (smp_initiator_test.cpp), and of the keys a device distributes
# afterwards (smp_keys_test.cpp), and that input counts only on an encrypted
# link (hid_encryption_test.cpp), under ASan and UBSan. No Haiku needed.
# From air/OS (src/tests/kits/bluetooth/le_sc_crypto_test/run.sh).
#
# usage: run.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../../../.." && pwd)
le=$top/src/servers/bluetooth/le
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

cc=${CC:-cc}
cxx=${CXX:-c++}
flags="-g -O1 -Wall -Wno-multichar -fsanitize=address,undefined -fno-omit-frame-pointer"
# getentropy() is in <sys/random.h> on Linux and macOS, in <unistd.h> on Haiku
[ "$(uname)" != Haiku ] && host="-include sys/random.h"

$cc $flags -c -I"$top/src/libs/microecc" -o "$work/LEP256.o" "$le/LEP256.c"
$cc $flags -c -I"$le/compat" -o "$work/LEAes.o" "$le/LEAes.c"
crypto="$work/LEP256.o $work/LEAes.o $le/LESecureConnectionsCrypto.cpp \
	$le/LELegacyPairingCrypto.cpp"

$cxx -std=c++17 $flags -I"$le" -include stdint.h -Duint8=uint8_t \
	-o "$work/le_sc_crypto_test" "$here/le_sc_crypto_test.cpp" $crypto
"$work/le_sc_crypto_test"

# micro-ecc has separate P-256 code for 32-bit systems (x86_gcc2h)
$cc $flags -DuECC_WORD_SIZE=4 -c -I"$top/src/libs/microecc" \
	-o "$work/LEP256-32.o" "$le/LEP256.c"
$cxx -std=c++17 $flags -I"$le" -include stdint.h -Duint8=uint8_t \
	-o "$work/le_sc_crypto_test-32" "$here/le_sc_crypto_test.cpp" \
	${crypto/LEP256.o/LEP256-32.o}
"$work/le_sc_crypto_test-32"

if [ -f "$here/smp_initiator_test.cpp" ]; then
	$cxx -std=c++17 $flags -I"$here/stub" -I"$le" \
		-include "$here/stub/SupportDefs.h" $host \
		-o "$work/smp_initiator_test" "$here/smp_initiator_test.cpp" \
		"$le/LESMPInitiator.cpp" "$le/LESMPChannel.cpp" $crypto -lpthread
	"$work/smp_initiator_test"
fi

if [ -f "$here/smp_keys_test.cpp" ]; then
	$cxx -std=c++17 $flags -I"$here/stub" -I"$le" -I"$top/headers/os" \
		-include "$here/stub/SupportDefs.h" \
		-o "$work/smp_keys_test" "$here/smp_keys_test.cpp" \
		"$le/LESMPKeys.cpp" "$le/LESMPChannel.cpp"
	"$work/smp_keys_test"
fi

if [ -f "$here/hid_encryption_test.cpp" ]; then
	$cxx -std=c++17 $flags -I"$here/stub" -I"$le" -I"$top/headers/os" \
		-include "$here/stub/SupportDefs.h" \
		-o "$work/hid_encryption_test" "$here/hid_encryption_test.cpp" \
		"$le/LEAttributeClient.cpp"
	"$work/hid_encryption_test"
fi
