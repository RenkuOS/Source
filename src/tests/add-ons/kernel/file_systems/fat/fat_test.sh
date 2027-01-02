#!/bin/sh

# This test require specially hacked fsx and fstorture binaries from here:
# https://github.com/thedrgreenthumb/fstools

TEST_DEV="/dev/disk/ata/1/master/raw"
TEST_MP="/mount"

MY_PATH=${PWD}

run_fstorture() # ${1} => block size
{
	echo "Run test with bs=${1} ..."

	mkfs -t fat ${TEST_DEV} TESTVOL

	mkdir -p ${TEST_MP}
	mount -t fat ${TEST_DEV} ${TEST_MP}

	if [ ! -f /bin/fstorture ]; then
		echo "Can not find test binary in ${PWD}"
		exit 1
	fi

	cp /bin/fstorture ${TEST_MP}/fstorture

	mkdir ${TEST_MP}/root0 ${TEST_MP}/root1
	cd ${TEST_MP} && ./fstorture root0 root1 1 -c 1000 nosoftlinks

	cd ${MY_PATH}

	sleep 5

	unmount ${TEST_MP}
	if [ "$?" -ne "0" ]; then
		echo "Can not unmount..."
		exit 1
	fi

	fsck.fat -f -n ${TEST_DEV}
	if [ "$?" -ne "0" ]; then
		echo "fsck.fat fail"
		exit 1
	fi
}

run_fsx() # ${1} => block size ${2} => features list
{
	echo "Run run_fsx_combined_parallel with bs=${1}"

	mkfs -t fat ${TEST_DEV} TESTVOL

	mkdir -p ${TEST_MP}
	mount -t fat ${TEST_DEV} ${TEST_MP}

	if [ ! -f /bin/fsx ]; then
		echo "Can not find test binary in ${PWD}"
		exit 1
	fi

	cp /bin/fsx ${TEST_MP}/fsx

	cd ${TEST_MP}

	NUM_OPS=2000
	SEED=0
	./fsx -S ${SEED} -N ${NUM_OPS}                       ./TEST_FILE0 &
	./fsx -S ${SEED} -l 5234123 -o 5156343 -N ${NUM_OPS} ./TEST_FILE1 &
	./fsx -S ${SEED} -l 2311244 -o 2311200 -N ${NUM_OPS} ./TEST_FILE2 &
	./fsx -S ${SEED} -l 8773121 -o 863672  -N ${NUM_OPS} ./TEST_FILE3 &
	./fsx -S ${SEED} -l 234521 -o 234521   -N ${NUM_OPS} ./TEST_FILE4 &
	./fsx -S ${SEED} -l 454321 -o 33       -N ${NUM_OPS} ./TEST_FILE5 &
	./fsx -S ${SEED} -l 7234125 -o 7876728 -N ${NUM_OPS} ./TEST_FILE6 &
	./fsx -S ${SEED} -l 5646463 -o 4626734 -N ${NUM_OPS} ./TEST_FILE7 &

	for job in `jobs -p`
	do
		wait $job
	done

	cd ${MY_PATH}

	sleep 5

	unmount ${TEST_MP}
	if [ "$?" -ne "0" ]; then
		echo "Can not unmount..."
		exit 1
	fi

	fsck.fat -f -n ${TEST_DEV}
	if [ "$?" -ne "0" ]; then
		echo "fsck.fat fail"
		exit 1
	fi
}

run_append() # append to a file of more than 65536 clusters right after mounting
{
	echo "Run append test ..."
	trap 'rm -f /tmp/append_base /tmp/append_tail' EXIT

	mkfs.fat -F 32 -s 1 ${TEST_DEV}
	dd if=/dev/urandom of=/tmp/append_base bs=1024 count=40000
	dd if=/dev/urandom of=/tmp/append_tail bs=1024 count=300

	mkdir -p ${TEST_MP}
	mount -t fat ${TEST_DEV} ${TEST_MP}
	cp /tmp/append_base ${TEST_MP}/append
	sleep 5
	unmount ${TEST_MP}

	mount -t fat ${TEST_DEV} ${TEST_MP}
	cat /tmp/append_tail >> ${TEST_MP}/append
	sleep 5
	unmount ${TEST_MP}
	if [ "$?" -ne "0" ]; then
		echo "Can not unmount..."
		exit 1
	fi

	mount -t fat ${TEST_DEV} ${TEST_MP}
	cat /tmp/append_base /tmp/append_tail | cmp - ${TEST_MP}/append
	if [ "$?" -ne "0" ]; then
		echo "append fail"
		exit 1
	fi
	unmount ${TEST_MP}

	fsck.fat -f -n ${TEST_DEV}
	if [ "$?" -ne "0" ]; then
		echo "fsck.fat fail"
		exit 1
	fi
}

# main()
pkgman install -y cmd:fstorture cmd:fsx cmd:fsck.fat cmd:mkfs.fat

run_append

FEATURES=""
run_fsx "1024" "$FEATURES"
run_fstorture "1024" "$FEATURES"

run_fsx "2048" "$FEATURES"
run_fstorture "2048" "$FEATURES"

run_fsx "4096" "$FEATURES"
run_fstorture "4096" "$FEATURES"

echo PASSED

