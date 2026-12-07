#!/usr/bin/env bash
set -euo pipefail

# Color codes for output
GREEN='\033[0;32m'
RED='\033[0;31m'
NC='\033[0m' # No Color

echo "=== cpdirect Test Suite ==="

# 1. Setup temporary test directory in the workspace
TEST_DIR="test_workspace"
rm -rf "$TEST_DIR"
mkdir -p "$TEST_DIR"

cleanup() {
    echo "Cleaning up test workspace..."
    rm -rf "$TEST_DIR"
}
trap cleanup EXIT

# Build the executable if not already built
make

# Reference executable
CPDIRECT="./cpdirect"

assert_files_equal() {
    local file1=$1
    local file2=$2
    if ! cmp -s "$file1" "$file2"; then
        echo -e "${RED}FAIL: Files $file1 and $file2 are not identical!${NC}"
        exit 1
    fi
}

echo -e "\n--- Test 1: Basic Copy of Various Sizes ---"
for size in 0 1 100 4095 4096 4097 8192 10000 2097152 3000000; do
    echo "Testing file size: $size bytes..."
    src="$TEST_DIR/src_$size.bin"
    dest="$TEST_DIR/dest_$size.bin"
    if [ "$size" -eq 0 ]; then
        touch "$src"
    else
        dd if=/dev/urandom of="$src" bs=1 count="$size" status=none
    fi

    $CPDIRECT "$src" "$dest"
    assert_files_equal "$src" "$dest"
done
echo -e "${GREEN}Test 1 Passed: Basic copy works for all sizes.${NC}"

echo -e "\n--- Test 2: Custom Block Sizes and Suffixes ---"
src="$TEST_DIR/large_src.bin"
dd if=/dev/urandom of="$src" bs=1024 count=4096 status=none # 4MB file

for bsize in "4096" "4K" "64K" "1M" "2M" "3M"; do
    echo "Testing with -b $bsize..."
    dest="$TEST_DIR/dest_b_$bsize.bin"
    $CPDIRECT -b "$bsize" "$src" "$dest"
    assert_files_equal "$src" "$dest"
done
echo -e "${GREEN}Test 2 Passed: Custom block sizes and suffixes work correctly.${NC}"

echo -e "\n--- Test 3: Hash Verification (-c) ---"
src="$TEST_DIR/hash_src.bin"
dd if=/dev/urandom of="$src" bs=1024 count=1024 status=none # 1MB file
dest="$TEST_DIR/hash_dest.bin"

# Test standard copy with hash verification
$CPDIRECT -c "$src" "$dest"
assert_files_equal "$src" "$dest"

# Test with simulated corruption (should fail)
echo "Testing hash check failure with simulated corruption..."
export CPDIRECT_TEST_CORRUPT=1
if $CPDIRECT -c "$src" "$dest" 2>/dev/null; then
    echo -e "${RED}FAIL: Hash check did not fail with simulated corruption!${NC}"
    exit 1
else
    echo "Success: Hash check failed as expected under corruption."
fi
unset CPDIRECT_TEST_CORRUPT
echo -e "${GREEN}Test 3 Passed: Hash verification works and catches corruption.${NC}"

echo -e "\n--- Test 4: Error Correction (-C) ---"
src="$TEST_DIR/correct_src.bin"
dd if=/dev/urandom of="$src" bs=1024 count=1024 status=none # 1MB file
dest="$TEST_DIR/correct_dest.bin"

# Test error correction with simulated corruption (should succeed by retrying)
echo "Testing automatic error correction..."
export CPDIRECT_TEST_CORRUPT=1
if $CPDIRECT -v -C "$src" "$dest"; then
    echo "Success: Error correction recovered from simulated corruption."
    assert_files_equal "$src" "$dest"
else
    echo -e "${RED}FAIL: Error correction failed to recover from corruption!${NC}"
    exit 1
fi
unset CPDIRECT_TEST_CORRUPT
echo -e "${GREEN}Test 4 Passed: Error correction successfully rewrites and verifies chunks.${NC}"

echo -e "\n--- Test 5: Attribute Preservation (-a) ---"
src="$TEST_DIR/attr_src.bin"
dest="$TEST_DIR/attr_dest.bin"
echo "hello attributes" > "$src"

# Change permissions to something recognizable: r--r--r-- (444)
chmod 444 "$src"
# Set back access and modification times to a specific date: 2020-01-01
touch -d "2020-01-01 12:00:00" "$src"

# Copy preserving attributes
$CPDIRECT -a "$src" "$dest"

# Verify permissions
src_perms=$(stat -c "%a" "$src")
dest_perms=$(stat -c "%a" "$dest")
if [ "$src_perms" != "$dest_perms" ]; then
    echo -e "${RED}FAIL: Permissions not preserved! Source: $src_perms, Dest: $dest_perms${NC}"
    exit 1
fi

# Verify timestamps (compare modification times)
src_mtime=$(stat -c "%Y" "$src")
dest_mtime=$(stat -c "%Y" "$dest")
if [ "$src_mtime" != "$dest_mtime" ]; then
    echo -e "${RED}FAIL: Timestamps not preserved! Source: $src_mtime, Dest: $dest_mtime${NC}"
    exit 1
fi
echo -e "${GREEN}Test 5 Passed: Attribute preservation works (permissions and timestamps).${NC}"

echo -e "\n--- Test 6: Recursive Copy (-r) ---"
src_dir="$TEST_DIR/src_recursive"
dest_dir="$TEST_DIR/dest_recursive"
mkdir -p "$src_dir/subdir1/subdir2"

echo "file1" > "$src_dir/file1.txt"
echo "file2" > "$src_dir/subdir1/file2.txt"
echo "file3" > "$src_dir/subdir1/subdir2/file3.txt"
ln -s "subdir1/file2.txt" "$src_dir/symlink1"

# Perform recursive copy
$CPDIRECT -r "$src_dir" "$dest_dir"

# Verify structure and contents
assert_files_equal "$src_dir/file1.txt" "$dest_dir/file1.txt"
assert_files_equal "$src_dir/subdir1/file2.txt" "$dest_dir/subdir1/file2.txt"
assert_files_equal "$src_dir/subdir1/subdir2/file3.txt" "$dest_dir/subdir1/subdir2/file3.txt"

# Verify symlink target
if [ ! -L "$dest_dir/symlink1" ]; then
    echo -e "${RED}FAIL: symlink1 in destination is not a symlink!${NC}"
    exit 1
fi
symlink_target=$(readlink "$dest_dir/symlink1")
if [ "$symlink_target" != "subdir1/file2.txt" ]; then
    echo -e "${RED}FAIL: Symlink target incorrect! Got: $symlink_target${NC}"
    exit 1
fi

echo -e "${GREEN}Test 6 Passed: Recursive copying of directories, files, and symlinks works.${NC}"

echo -e "\n--- Test 7: Multiple Sources ---"
src1="$TEST_DIR/multi1.txt"
src2="$TEST_DIR/multi2.txt"
echo "multi1" > "$src1"
echo "multi2" > "$src2"
multi_dest_dir="$TEST_DIR/multi_dest"
mkdir -p "$multi_dest_dir"

$CPDIRECT "$src1" "$src2" "$multi_dest_dir"

assert_files_equal "$src1" "$multi_dest_dir/multi1.txt"
assert_files_equal "$src2" "$multi_dest_dir/multi2.txt"
echo -e "${GREEN}Test 7 Passed: Multiple source files copied to destination directory successfully.${NC}"

echo -e "\n--- Test 8: Ctrl-C Interruption and Deletion ---"
src="$TEST_DIR/ctrlc_src.bin"
dest1="$TEST_DIR/ctrlc_dest1.bin"
dest2="$TEST_DIR/ctrlc_dest2.bin"

# Create a 100MB source file to ensure copying takes enough time
dd if=/dev/zero of="$src" bs=1M count=100 status=none

echo "Testing Ctrl-C with 'y' (delete file)..."
(sleep 0.2; pkill -INT -x cpdirect; echo "y") | $CPDIRECT "$src" "$dest1" -b 4K || true

sleep 0.3

if [ -f "$dest1" ]; then
    echo -e "${RED}FAIL: dest1 still exists after Ctrl-C + 'y'!${NC}"
    exit 1
else
    echo "Success: dest1 was deleted on Ctrl-C + 'y'."
fi

echo "Testing Ctrl-C with 'n' (keep file)..."
(sleep 0.2; pkill -INT -x cpdirect; echo "n") | $CPDIRECT "$src" "$dest2" -b 4K || true

sleep 0.3

if [ ! -f "$dest2" ]; then
    echo -e "${RED}FAIL: dest2 does not exist after Ctrl-C + 'n'!${NC}"
    exit 1
else
    echo "Success: dest2 was kept on Ctrl-C + 'n'."
fi
echo -e "${GREEN}Test 8 Passed: Ctrl-C handler works correctly.${NC}"

echo -e "\n--- Test 9: Verbose Progress & ETA Output (-v) ---"
v_src1="$TEST_DIR/v_src1.bin"
v_dest1="$TEST_DIR/v_dest1.bin"
v_out="$TEST_DIR/v_out.txt"
v_norm="$TEST_DIR/v_norm.txt"
dd if=/dev/urandom of="$v_src1" bs=1024 count=1024 status=none # 1MB file

$CPDIRECT -v -b 64K "$v_src1" "$v_dest1" > "$v_out"
assert_files_equal "$v_src1" "$v_dest1"
tr '\r' '\n' < "$v_out" > "$v_norm"

if ! grep -qF "[chunk 16/16, 100%, ETA 00:00]" "$v_norm"; then
    echo -e "${RED}FAIL: Single-file verbose output missing final 100% ETA 00:00 line!${NC}"
    cat "$v_norm"
    exit 1
fi
if ! grep -qE "ETA [0-9]+:[0-9]{2}\]" "$v_norm"; then
    echo -e "${RED}FAIL: Single-file verbose output missing numeric ETA!${NC}"
    cat "$v_norm"
    exit 1
fi
if grep -qF "total ETA" "$v_norm"; then
    echo -e "${RED}FAIL: Single-file verbose output should not include 'total ETA'!${NC}"
    cat "$v_norm"
    exit 1
fi

v_m1="$TEST_DIR/v_multi1.bin"
v_m2="$TEST_DIR/v_multi2.bin"
v_m3="$TEST_DIR/v_multi3.bin"
v_mdir="$TEST_DIR/v_multi_dest"
mkdir -p "$v_mdir"
dd if=/dev/urandom of="$v_m1" bs=1024 count=512 status=none
dd if=/dev/urandom of="$v_m2" bs=1024 count=512 status=none
dd if=/dev/urandom of="$v_m3" bs=1024 count=512 status=none

$CPDIRECT -v -b 64K "$v_m1" "$v_m2" "$v_m3" "$v_mdir" > "$v_out"
assert_files_equal "$v_m1" "$v_mdir/v_multi1.bin"
assert_files_equal "$v_m2" "$v_mdir/v_multi2.bin"
assert_files_equal "$v_m3" "$v_mdir/v_multi3.bin"
tr '\r' '\n' < "$v_out" > "$v_norm"

if ! grep -qE "ETA [0-9]+:[0-9]{2}, total ETA [0-9]+:[0-9]{2}\]" "$v_norm"; then
    echo -e "${RED}FAIL: Multi-file verbose output missing numeric ETA and total ETA!${NC}"
    cat "$v_norm"
    exit 1
fi
last_line=$(awk 'NF { last = $0 } END { print last }' "$v_norm")
if [[ "$last_line" != *"100%, ETA 00:00, total ETA 00:00]" ]]; then
    echo -e "${RED}FAIL: Multi-file final progress line unexpected: $last_line${NC}"
    exit 1
fi

v_cdir="$TEST_DIR/v_check_dest"
mkdir -p "$v_cdir"
$CPDIRECT -v -c -b 64K "$v_m1" "$v_m2" "$v_cdir" > "$v_out"
assert_files_equal "$v_m1" "$v_cdir/v_multi1.bin"
assert_files_equal "$v_m2" "$v_cdir/v_multi2.bin"
tr '\r' '\n' < "$v_out" > "$v_norm"

if ! grep -qE -e "-> .*ETA .*, total ETA " "$v_norm"; then
    echo -e "${RED}FAIL: Multi-file -v -c output missing ETA/total ETA on copy pass!${NC}"
    cat "$v_norm"
    exit 1
fi
if ! grep -qE "verifying .*ETA .*, total ETA " "$v_norm"; then
    echo -e "${RED}FAIL: Multi-file -v -c output missing ETA/total ETA on verify pass!${NC}"
    cat "$v_norm"
    exit 1
fi
last_line=$(awk 'NF { last = $0 } END { print last }' "$v_norm")
if [[ "$last_line" != *"verifying "* ]] || [[ "$last_line" != *"100%, ETA 00:00, total ETA 00:00]" ]]; then
    echo -e "${RED}FAIL: Multi-file -v -c final progress line unexpected: $last_line${NC}"
    exit 1
fi

v_rsrc="$TEST_DIR/v_rec_src"
v_rdest="$TEST_DIR/v_rec_dest"
mkdir -p "$v_rsrc/sub"
dd if=/dev/urandom of="$v_rsrc/a.bin" bs=1024 count=512 status=none
dd if=/dev/urandom of="$v_rsrc/sub/b.bin" bs=1024 count=512 status=none
touch "$v_rsrc/empty.bin"
ln -s "a.bin" "$v_rsrc/link_a"

$CPDIRECT -v -r -b 64K "$v_rsrc" "$v_rdest" > "$v_out"
assert_files_equal "$v_rsrc/a.bin" "$v_rdest/a.bin"
assert_files_equal "$v_rsrc/sub/b.bin" "$v_rdest/sub/b.bin"
assert_files_equal "$v_rsrc/empty.bin" "$v_rdest/empty.bin"
if [ ! -L "$v_rdest/link_a" ] || [ "$(readlink "$v_rdest/link_a")" != "a.bin" ]; then
    echo -e "${RED}FAIL: Recursive -v copy did not preserve symlink!${NC}"
    exit 1
fi
tr '\r' '\n' < "$v_out" > "$v_norm"
if ! grep -qF "total ETA" "$v_norm"; then
    echo -e "${RED}FAIL: Recursive multi-file -v output missing 'total ETA'!${NC}"
    cat "$v_norm"
    exit 1
fi
last_line=$(awk 'NF { last = $0 } END { print last }' "$v_norm")
if [[ "$last_line" != *"ETA 00:00, total ETA 00:00]" ]]; then
    echo -e "${RED}FAIL: Recursive multi-file -v final progress line unexpected: $last_line${NC}"
    exit 1
fi
echo -e "${GREEN}Test 9 Passed: Verbose ETA and total ETA output works correctly.${NC}"

echo -e "\n${GREEN}ALL TESTS PASSED SUCCESSFULLY!${NC}"
