# cpdirect

`cpdirect` is a high-performance, cache-bypassing Linux command-line file copy
utility written in C. It enforces direct I/O (`O_DIRECT`) for all read and
write operations on regular files, ensuring that the operating system page
cache is completely bypassed. It also offers advanced features for data
integrity verification via in-memory chunk hashing and automatic error
correction.

---

## Key Concepts

### Bypassing the Page Cache
Standard copy utilities (like GNU `cp`) use buffered I/O, meaning data is read
from the source into the OS page cache and written to the destination through
the cache. While this improves performance for repeated reads, copying large
amounts of data can pollute the page cache, pushing out active applications and
system caches.
`cpdirect` opens files using the `O_DIRECT` flag, meaning:
* Data is transferred directly between the storage device and the application
  memory buffer.
* No storage-backed memory page is created in the Linux kernel cache.
* Rereading the destination file guarantees a real hardware read from the
  physical disk, rather than a cache hit.

### Sector Alignment Constraints
Linux direct I/O imposes strict alignment rules. The system calls `read(2)` and
`write(2)` under `O_DIRECT` will fail with `EINVAL` unless:
1. **Memory Pointer**: The address of the user-space buffer is aligned to a
   multiple of the logical block size of the storage device (typically 4096
   bytes or 512 bytes).
2. **File Offset**: The read or write offset in the file is a multiple of the
   block size.
3. **Data Length**: The size of the data being read or written is a multiple of
   the block size.

#### How `cpdirect` Resolves Alignment for Arbitrary File Sizes:
* **Aligned Buffers**: Memory buffers are allocated using `posix_memalign`,
  aligned to 4096-byte boundaries.
* **Offset Alignment**: Operations are tracked in multiples of the
  user-selected block size (which is rounded to a multiple of 4096 bytes).
* **Final Chunk Padding**: If the final chunk of a file does not align to the
  block boundary (e.g. a 5,000-byte file), `cpdirect` rounds the write size up
  to the next block multiple (8,192 bytes), pads the trailing buffer space
  with zeros, performs the aligned `O_DIRECT` write, and subsequently uses
  `ftruncate(2)` to restore the file to its exact original size. This ensures
  strict direct I/O compatibility while preserving exact file sizes.
* **Data and Metadata Flushing**: Although `O_DIRECT` bypasses the OS page
  cache, it does not guarantee that the storage hardware's internal volatile
  caches are flushed, nor does it guarantee that filesystem metadata (such as
  timestamps, file sizes, or permissions) are written persistently. To ensure
  full data persistence, `cpdirect` calls `fsync(2)` on the destination file
  descriptor after the copying, truncation, and attribute preservation are
  complete, making sure all data and metadata are committed to physical
  storage.

---

## Command Line Syntax

```bash
cpdirect [options] [source_file1] [source_file2] ... [source_fileN] [destination]
```

* If a single source file is specified, the destination can be a file or a
  directory.
* If multiple source files are specified, the destination **must** be a
  directory.

---

## Command Line Options

### `-b <chunk_size>`
Set the buffer chunk size for each read, write, and check operation.
* **Default**: `2M` (2 Megabytes).
* **Supported Suffixes**: Suffixes `K`/`k` (Kilobytes), `M`/`m` (Megabytes), and
  `G`/`g` (Gigabytes) are supported (e.g., `-b 4K`, `-b 64K`, `-b 1M`).
* **Alignment Enforcement**: The value is automatically rounded up to the
  nearest multiple of 4096 bytes to ensure direct I/O compatibility.

### `-c`
Enable chunk-level data integrity verification.
* **How it works**: For each copied chunk, `cpdirect` calculates a SHA-256 hash
  of the source data in memory. After writing the block to the destination, it
  rereads the block from the disk using direct I/O (guaranteeing a physical
  disk read rather than page cache retrieval), computes the hash of the reread
  data, and compares the hashes.
* **Behavior on Failure**: If a hash mismatch is detected, copying halts
  immediately, and a verification error is printed.

### `-C`
Enable automatic write correction (implies `-c`).
* **How it works**: Operates similarly to `-c`, but if a hash mismatch is
  detected on reread, instead of failing immediately, `cpdirect` rewrites the
  chunk and rechecks it.
* **Retry Limit**: Up to `5` write-and-verify attempts are performed per block.
  If the block cannot be successfully written and verified after 5 retries, the
  copy operation fails.

### `-v`
Enable verbose output.
* Prints real-time file copy progress showing chunks and percentages.
* Emits warnings if write retries occur under the error-correction flag (`-C`).

### `-a`
Preserve file attributes.
* **Permissions**: Preserves exact permission bits (including suid, sgid, and
  sticky bits).
* **Ownership**: Attempts to preserve user and group ownership (UID/GID).
  Non-root users will trigger non-fatal warnings if ownership preservation is
  blocked by system permissions.
* **Timestamps**: Preserves exact high-resolution access time (atime) and
  modification time (mtime).

### `-r`
Enable recursive copying.
* If one of the source paths is a directory, `cpdirect` recursively replicates
  the directory hierarchy.
* Recreates directories, nested structures, symlinks (pointing to their
  original targets), and handles special files like named pipes (FIFOs) or
  device nodes.

---

## Compilation

Build the executable using the provided `Makefile`:

```bash
make
```

To clean up build artifacts:

```bash
make clean
```

---

## Running Tests

An automated Bash test suite is included in `test.sh`. It compiles the binary,
sets up temporary files of varying sizes (from 0 bytes to 3MB), and tests custom
chunk sizes, verification `-c`, error-correction `-C` (using a simulated
bit-flip corruption mode), attribute preservation `-a`, and recursive folder
structure reproduction `-r`.

Run the tests using:

```bash
./test.sh
```
