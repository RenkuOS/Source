#!/bin/sh

# This test require specially hacked fsx and fstorture binaries from here:
# https://github.com/thedrgreenthumb/fstools

# All data on the given device is lost.

TEST_DEV="$1"
TEST_MP="/mount"

if [ $# -ne 1 ] || [ ! -e "${TEST_DEV}" ]; then
	echo "Usage: $0 <device>"
	echo "Formats <device> several times, ALL DATA ON IT IS LOST."
	echo "Example: $0 /dev/disk/ata/1/master/raw"
	exit 1
fi

# df prints the full path.
TEST_DEV=`realpath "$TEST_DEV"`

# "raw" is the whole disk, so none of its partitions may be mounted either.
if df | grep -qF "${TEST_DEV%raw}"; then
	echo "${TEST_DEV} is in use, unmount its volumes first."
	exit 1
fi

MY_PATH=${PWD}

check() # ${1} => exit status ${2} => name of the step
{
	if [ "${1}" -ne "0" ]; then
		echo "${2} fail"
		exit 1
	fi
}

run_fstorture() # ${1} => block size ${2} => features list
{
	echo "Run test with bs=${1} and features ${2} ..."

	mkfs.ext3 -b ${1} ${2} -F ${TEST_DEV}
	check $? "mkfs.ext3"
	dumpe2fs ${TEST_DEV} | grep 'Filesystem features'

	mkdir -p ${TEST_MP}
	mount -t ext2 ${TEST_DEV} ${TEST_MP}
	check $? "mount"

	if [ ! -f /bin/fstorture ]; then
		echo "Can not find test binary in ${PWD}"
		exit 1
	fi

	cp /bin/fstorture ${TEST_MP}/fstorture

	mkdir ${TEST_MP}/root0 ${TEST_MP}/root1
	cd ${TEST_MP} && ./fstorture root0 root1 1 -c 1000 nosoftlinks
	TEST_STATUS=$?

	cd ${MY_PATH}

	sleep 5

	unmount ${TEST_MP}
	if [ "$?" -ne "0" ]; then
		echo "Can not unmount..."
		exit 1
	fi

	e2fsck -f -n ${TEST_DEV}
	if [ "$?" -ne "0" ]; then
		echo "e2fsck fail"
		exit 1
	fi

	check ${TEST_STATUS} "fstorture"
}

run_fsx() # ${1} => block size ${2} => features list
{
	echo "Run run_fsx_combined_parallel with bs=${1} and features ${2} ..."

	mkfs.ext3 -b ${1} ${2} -F ${TEST_DEV}
	check $? "mkfs.ext3"
	dumpe2fs ${TEST_DEV} | grep 'Filesystem features'

	mkdir -p ${TEST_MP}
	mount -t ext2 ${TEST_DEV} ${TEST_MP}
	check $? "mount"

	if [ ! -f /bin/fsx ]; then
		echo "Can not find test binary in ${PWD}"
		exit 1
	fi

	cp /bin/fsx ${TEST_MP}/fsx

	cd ${TEST_MP}

	NUM_OPS=2000
	SEED=0
	JOBS=""
	./fsx -S ${SEED} -N ${NUM_OPS}                       ./TEST_FILE0 &
	JOBS="$JOBS $!"
	./fsx -S ${SEED} -l 5234123 -o 5156343 -N ${NUM_OPS} ./TEST_FILE1 &
	JOBS="$JOBS $!"
	./fsx -S ${SEED} -l 2311244 -o 2311200 -N ${NUM_OPS} ./TEST_FILE2 &
	JOBS="$JOBS $!"
	./fsx -S ${SEED} -l 8773121 -o 863672  -N ${NUM_OPS} ./TEST_FILE3 &
	JOBS="$JOBS $!"
	./fsx -S ${SEED} -l 234521 -o 234521   -N ${NUM_OPS} ./TEST_FILE4 &
	JOBS="$JOBS $!"
	./fsx -S ${SEED} -l 454321 -o 33       -N ${NUM_OPS} ./TEST_FILE5 &
	JOBS="$JOBS $!"
	./fsx -S ${SEED} -l 7234125 -o 7876728 -N ${NUM_OPS} ./TEST_FILE6 &
	JOBS="$JOBS $!"
	./fsx -S ${SEED} -l 5646463 -o 4626734 -N ${NUM_OPS} ./TEST_FILE7 &
	JOBS="$JOBS $!"

	TEST_STATUS=0
	for job in $JOBS
	do
		wait $job || TEST_STATUS=1
	done

	cd ${MY_PATH}

	sleep 5

	unmount ${TEST_MP}
	if [ "$?" -ne "0" ]; then
		echo "Can not unmount..."
		exit 1
	fi

	e2fsck -f -n ${TEST_DEV}
	if [ "$?" -ne "0" ]; then
		echo "e2fsck fail"
		exit 1
	fi

	check ${TEST_STATUS} "fsx"
}

# main()
pkgman install -y cmd:fstorture cmd:fsx cmd:e2fsck

FEATURES="-O huge_file -O dir_nlink -O extent"
run_fsx "1024" "$FEATURES"
run_fstorture "1024" "$FEATURES"

run_fsx "2048" "$FEATURES"
run_fstorture "2048" "$FEATURES"

run_fsx "4096" "$FEATURES"
run_fstorture "4096" "$FEATURES"

#run_fsx "64k" "-O huge_file -O dir_nlink -O extent"
#run_fstorture "64k" "-O huge_file -O dir_nlink -O extent"

FEATURES="$FEATURES -O 64bit"

run_fsx "1024" "$FEATURES"
run_fstorture "1024" "$FEATURES"

run_fsx "2048" "$FEATURES"
run_fstorture "2048" "$FEATURES"

run_fsx "4096" "$FEATURES"
run_fstorture "4096" "$FEATURES"

FEATURES="$FEATURES -O metadata_csum"

run_fsx "1024" "$FEATURES"
run_fstorture "1024" "$FEATURES"

run_fsx "2048" "$FEATURES"
run_fstorture "2048" "$FEATURES"

run_fsx "4096" "$FEATURES"
run_fstorture "4096" "$FEATURES"

echo PASSED

