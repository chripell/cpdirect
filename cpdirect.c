#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <utime.h>
#include <sys/time.h>
#include <time.h>
#include <signal.h>
#include "sha256.h"

static volatile const char *g_current_dest = NULL;

static size_t safe_strlen(const char *s) {
    size_t len = 0;
    while (s && s[len]) {
        len++;
    }
    return len;
}

static void sigint_handler(int sig) {
    (void)sig;
    if (g_current_dest) {
        const char *msg1 = "\ncpdirect: Copy interrupted. Delete partially copied file '";
        write(STDERR_FILENO, msg1, safe_strlen(msg1));
        write(STDERR_FILENO, (const char *)g_current_dest, safe_strlen((const char *)g_current_dest));
        const char *msg2 = "'? (y/N): ";
        write(STDERR_FILENO, msg2, safe_strlen(msg2));
        
        char buf[128];
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n > 0 && (buf[0] == 'y' || buf[0] == 'Y')) {
            unlink((const char *)g_current_dest);
            const char *deleted_msg = "File deleted.\n";
            write(STDERR_FILENO, deleted_msg, safe_strlen(deleted_msg));
        } else {
            const char *kept_msg = "File kept.\n";
            write(STDERR_FILENO, kept_msg, safe_strlen(kept_msg));
        }
    }
    signal(SIGINT, SIG_DFL);
    raise(SIGINT);
}


typedef struct {
    long long chunk_size;
    int check_hash;      // -c
    int correct_errors;  // -C
    int verbose;         // -v
    int preserve_attrs;  // -a
    int recursive;       // -r
} Options;

typedef struct {
    long long total_files;         // Total regular files discovered by pre-scan
    long long total_write_bytes;   // Total bytes to write across all sources (Pass 1)
    long long write_done_bytes;    // Bytes written so far (Pass 1)
    long long total_verify_bytes;  // Total bytes to verify across all sources (Pass 2; 0 if !check_hash)
    long long verify_done_bytes;   // Bytes verified so far (Pass 2)
    double overall_start_time;     // CLOCK_MONOTONIC timestamp when copying begins
    double verify_elapsed_sec;     // Accumulated duration of completed Pass 2 runs
    int is_tty;                    // isatty(STDOUT_FILENO)
} ProgressState;

static double get_monotonic_time(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) {
        return 0.0;
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void format_eta(double seconds, char *buf, size_t buf_size) {
    if (seconds < 0.0) {
        snprintf(buf, buf_size, "--:--");
        return;
    }
    if (seconds > 35999999.0) {
        seconds = 35999999.0;
    }
    long long total_secs = (long long)(seconds + 0.5);
    long long hours = total_secs / 3600;
    long long mins = (total_secs % 3600) / 60;
    long long secs = total_secs % 60;
    if (hours > 0) {
        snprintf(buf, buf_size, "%lld:%02lld:%02lld", hours, mins, secs);
    } else {
        snprintf(buf, buf_size, "%02lld:%02lld", mins, secs);
    }
}

static double compute_file_eta(long long done_bytes, long long total_bytes, double elapsed_sec) {
    long long rem = (total_bytes > done_bytes) ? (total_bytes - done_bytes) : 0;
    if (rem == 0) {
        return 0.0;
    }
    if (done_bytes <= 0 || elapsed_sec < 1e-6) {
        return -1.0;
    }
    return (double)rem / ((double)done_bytes / elapsed_sec);
}

static double compute_total_eta(const ProgressState *progress, double now, double curr_pass2_elapsed) {
    if (!progress) {
        return -1.0;
    }
    long long rem_write = (progress->total_write_bytes > progress->write_done_bytes)
                              ? (progress->total_write_bytes - progress->write_done_bytes)
                              : 0;
    long long rem_verify = (progress->total_verify_bytes > progress->verify_done_bytes)
                               ? (progress->total_verify_bytes - progress->verify_done_bytes)
                               : 0;
    if (rem_write == 0 && rem_verify == 0) {
        return 0.0;
    }

    double total_elapsed = now - progress->overall_start_time;
    if (total_elapsed < 0.0) total_elapsed = 0.0;

    double verify_elapsed = progress->verify_elapsed_sec + curr_pass2_elapsed;
    if (verify_elapsed < 0.0) verify_elapsed = 0.0;

    double write_elapsed = total_elapsed - verify_elapsed;
    if (write_elapsed < 0.0) write_elapsed = 0.0;

    double write_rate = (progress->write_done_bytes > 0 && write_elapsed >= 1e-6)
                            ? ((double)progress->write_done_bytes / write_elapsed)
                            : 0.0;
    double verify_rate = (progress->verify_done_bytes > 0 && verify_elapsed >= 1e-6)
                             ? ((double)progress->verify_done_bytes / verify_elapsed)
                             : 0.0;

    double eta = 0.0;
    if (rem_write > 0) {
        if (write_rate <= 0.0) {
            return -1.0;
        }
        eta += (double)rem_write / write_rate;
    }
    if (rem_verify > 0) {
        double eff_verify_rate = (verify_rate > 0.0) ? verify_rate : write_rate;
        if (eff_verify_rate <= 0.0) {
            return -1.0;
        }
        eta += (double)rem_verify / eff_verify_rate;
    }
    return eta;
}

static void progress_skip_bytes(ProgressState *progress, long long skipped_write, long long skipped_verify) {
    if (!progress) {
        return;
    }
    if (skipped_write > 0) {
        progress->total_write_bytes -= skipped_write;
        if (progress->total_write_bytes < progress->write_done_bytes) {
            progress->total_write_bytes = progress->write_done_bytes;
        }
    }
    if (skipped_verify > 0) {
        progress->total_verify_bytes -= skipped_verify;
        if (progress->total_verify_bytes < progress->verify_done_bytes) {
            progress->total_verify_bytes = progress->verify_done_bytes;
        }
    }
}

static void print_progress(const char *src, const char *dest, int verifying,
                           long long chunk_num, long long total_chunks, int percent,
                           double file_eta, const ProgressState *progress,
                           double now, double curr_pass2_elapsed) {
    char file_eta_str[32];
    format_eta(file_eta, file_eta_str, sizeof(file_eta_str));

    int show_total = (progress && progress->total_files > 1);
    char total_eta_str[32];
    if (show_total) {
        double total_eta = compute_total_eta(progress, now, curr_pass2_elapsed);
        format_eta(total_eta, total_eta_str, sizeof(total_eta_str));
    }

    if (!verifying) {
        if (show_total) {
            printf("\rcpdirect: '%s' -> '%s' [chunk %lld/%lld, %d%%, ETA %s, total ETA %s]",
                   src, dest, chunk_num, total_chunks, percent, file_eta_str, total_eta_str);
        } else {
            printf("\rcpdirect: '%s' -> '%s' [chunk %lld/%lld, %d%%, ETA %s]",
                   src, dest, chunk_num, total_chunks, percent, file_eta_str);
        }
    } else {
        if (show_total) {
            printf("\rcpdirect: verifying '%s' [chunk %lld/%lld, %d%%, ETA %s, total ETA %s]",
                   dest, chunk_num, total_chunks, percent, file_eta_str, total_eta_str);
        } else {
            printf("\rcpdirect: verifying '%s' [chunk %lld/%lld, %d%%, ETA %s]",
                   dest, chunk_num, total_chunks, percent, file_eta_str);
        }
    }

    if (progress && progress->is_tty) {
        fputs("\033[K", stdout);
    }
    fflush(stdout);
}

static void scan_path(const char *path, const Options *opts, ProgressState *progress) {
    struct stat st;
    if (lstat(path, &st) < 0) {
        return;
    }

    if (S_ISREG(st.st_mode)) {
        progress->total_files++;
        progress->total_write_bytes += st.st_size;
        if (opts->check_hash) {
            progress->total_verify_bytes += st.st_size;
        }
    } else if (S_ISDIR(st.st_mode) && opts->recursive) {
        DIR *dir = opendir(path);
        if (!dir) {
            return;
        }
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            char next_path[8192];
            int n = snprintf(next_path, sizeof(next_path), "%s/%s", path, entry->d_name);
            if (n < 0 || (size_t)n >= sizeof(next_path)) {
                continue;
            }
            scan_path(next_path, opts, progress);
        }
        closedir(dir);
    }
}

static int should_corrupt_once(void) {
    static int already_corrupted = 0;
    const char *env = getenv("CPDIRECT_TEST_CORRUPT");
    if (env && strcmp(env, "1") == 0 && !already_corrupted) {
        already_corrupted = 1;
        return 1;
    }
    return 0;
}

static long long parse_size(const char *str) {
    char *endptr;
    long long val = strtoll(str, &endptr, 10);
    if (endptr == str || val <= 0) {
        return -1;
    }
    if (*endptr != '\0') {
        if ((*endptr == 'K' || *endptr == 'k') && *(endptr + 1) == '\0') {
            val *= 1024;
        } else if ((*endptr == 'M' || *endptr == 'm') && *(endptr + 1) == '\0') {
            val *= 1024 * 1024;
        } else if ((*endptr == 'G' || *endptr == 'g') && *(endptr + 1) == '\0') {
            val *= 1024 * 1024 * 1024;
        } else {
            return -1;
        }
    }
    return val;
}

static void strip_trailing_slashes(char *path) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        path[len - 1] = '\0';
        len--;
    }
}

int copy_recursive(const char *src, const char *dest, const Options *opts, ProgressState *progress);

int copy_file(const char *src, const char *dest, const Options *opts, ProgressState *progress) {
    struct stat src_stat;
    if (lstat(src, &src_stat) < 0) {
        fprintf(stderr, "cpdirect: cannot stat '%s': %s\n", src, strerror(errno));
        return -1;
    }

    if (S_ISDIR(src_stat.st_mode)) {
        if (!opts->recursive) {
            fprintf(stderr, "cpdirect: -r not specified; omitting directory '%s'\n", src);
            return -1;
        }
        return copy_recursive(src, dest, opts, progress);
    }

    // Handle symlinks
    if (S_ISLNK(src_stat.st_mode)) {
        char target[4096];
        ssize_t len = readlink(src, target, sizeof(target) - 1);
        if (len < 0) {
            fprintf(stderr, "cpdirect: cannot read symlink '%s': %s\n", src, strerror(errno));
            return -1;
        }
        target[len] = '\0';

        unlink(dest);

        if (symlink(target, dest) < 0) {
            fprintf(stderr, "cpdirect: cannot create symlink '%s' -> '%s': %s\n", dest, target, strerror(errno));
            return -1;
        }

        if (opts->preserve_attrs) {
            if (lchown(dest, src_stat.st_uid, src_stat.st_gid) < 0) {
                if (errno != EPERM) {
                    fprintf(stderr, "cpdirect: warning: failed to preserve symlink owner of '%s': %s\n", dest, strerror(errno));
                }
            }
            struct timespec times[2];
            times[0] = src_stat.st_atim;
            times[1] = src_stat.st_mtim;
            if (utimensat(AT_FDCWD, dest, times, AT_SYMLINK_NOFOLLOW) < 0) {
                fprintf(stderr, "cpdirect: warning: failed to preserve symlink times of '%s': %s\n", dest, strerror(errno));
            }
        }
        return 0;
    }

    // Handle FIFOs
    if (S_ISFIFO(src_stat.st_mode)) {
        unlink(dest);
        if (mkfifo(dest, src_stat.st_mode & 07777) < 0) {
            fprintf(stderr, "cpdirect: cannot create FIFO '%s': %s\n", dest, strerror(errno));
            return -1;
        }
        if (opts->preserve_attrs) {
            if (chown(dest, src_stat.st_uid, src_stat.st_gid) < 0 && errno != EPERM) {
                fprintf(stderr, "cpdirect: warning: failed to preserve FIFO owner of '%s': %s\n", dest, strerror(errno));
            }
            struct timespec times[2];
            times[0] = src_stat.st_atim;
            times[1] = src_stat.st_mtim;
            if (utimensat(AT_FDCWD, dest, times, 0) < 0) {
                fprintf(stderr, "cpdirect: warning: failed to preserve FIFO times of '%s': %s\n", dest, strerror(errno));
            }
        }
        return 0;
    }

    // Handle Block or Character Devices
    if (S_ISBLK(src_stat.st_mode) || S_ISCHR(src_stat.st_mode)) {
        unlink(dest);
        if (mknod(dest, src_stat.st_mode, src_stat.st_rdev) < 0) {
            fprintf(stderr, "cpdirect: cannot create special device file '%s': %s\n", dest, strerror(errno));
            return -1;
        }
        if (opts->preserve_attrs) {
            if (chown(dest, src_stat.st_uid, src_stat.st_gid) < 0 && errno != EPERM) {
                fprintf(stderr, "cpdirect: warning: failed to preserve device owner of '%s': %s\n", dest, strerror(errno));
            }
            struct timespec times[2];
            times[0] = src_stat.st_atim;
            times[1] = src_stat.st_mtim;
            if (utimensat(AT_FDCWD, dest, times, 0) < 0) {
                fprintf(stderr, "cpdirect: warning: failed to preserve device times of '%s': %s\n", dest, strerror(errno));
            }
        }
        return 0;
    }

    if (!S_ISREG(src_stat.st_mode)) {
        fprintf(stderr, "cpdirect: unsupported file type for '%s'\n", src);
        return -1;
    }

    int src_fd = open(src, O_RDONLY | O_DIRECT);
    if (src_fd < 0) {
        fprintf(stderr, "cpdirect: cannot open source file '%s' with O_DIRECT: %s. Direct I/O might not be supported.\n", src, strerror(errno));
        progress_skip_bytes(progress, src_stat.st_size, opts->check_hash ? src_stat.st_size : 0);
        return -1;
    }

    int dest_fd = open(dest, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, src_stat.st_mode);
    if (dest_fd < 0) {
        fprintf(stderr, "cpdirect: cannot open destination file '%s' with O_DIRECT: %s. Direct I/O might not be supported.\n", dest, strerror(errno));
        close(src_fd);
        progress_skip_bytes(progress, src_stat.st_size, opts->check_hash ? src_stat.st_size : 0);
        return -1;
    }

    g_current_dest = dest;

    uint8_t *src_buf = NULL;
    uint8_t *dest_buf = NULL;
    uint8_t (*hashes)[32] = NULL;

    if (posix_memalign((void **)&src_buf, 4096, opts->chunk_size) != 0) {
        fprintf(stderr, "cpdirect: memory allocation failed for src_buf\n");
        close(src_fd);
        close(dest_fd);
        g_current_dest = NULL;
        progress_skip_bytes(progress, src_stat.st_size, opts->check_hash ? src_stat.st_size : 0);
        return -1;
    }

    if (opts->check_hash || opts->correct_errors) {
        if (posix_memalign((void **)&dest_buf, 4096, opts->chunk_size) != 0) {
            fprintf(stderr, "cpdirect: memory allocation failed for dest_buf\n");
            free(src_buf);
            close(src_fd);
            close(dest_fd);
            g_current_dest = NULL;
            progress_skip_bytes(progress, src_stat.st_size, opts->check_hash ? src_stat.st_size : 0);
            return -1;
        }
    }

    long long file_size = src_stat.st_size;
    long long off = 0;
    long long total_chunks = (file_size + opts->chunk_size - 1) / opts->chunk_size;
    if (total_chunks == 0) total_chunks = 1;

    if (opts->check_hash || opts->correct_errors) {
        hashes = calloc(total_chunks, 32);
        if (!hashes) {
            fprintf(stderr, "cpdirect: memory allocation failed for hashes\n");
            if (dest_buf) free(dest_buf);
            free(src_buf);
            close(src_fd);
            close(dest_fd);
            g_current_dest = NULL;
            progress_skip_bytes(progress, src_stat.st_size, opts->check_hash ? src_stat.st_size : 0);
            return -1;
        }
    }

    int result = 0;

    // --- PASS 1: Write and Hash ---
    double pass1_start = opts->verbose ? get_monotonic_time() : 0.0;
    if (opts->verbose) {
        if (file_size == 0) {
            print_progress(src, dest, 0, 1, 1, 100, 0.0, progress, pass1_start, 0.0);
        } else {
            print_progress(src, dest, 0, 1, total_chunks, 0, -1.0, progress, pass1_start, 0.0);
        }
    }

    while (off < file_size) {
        long long rem = file_size - off;
        long long curr_chunk = (rem > opts->chunk_size) ? opts->chunk_size : rem;

        long long write_size = ((curr_chunk + 4095) / 4096) * 4096;
        if (write_size == 0) {
            write_size = 4096;
        }

        ssize_t bytes_read = pread(src_fd, src_buf, write_size, off);
        if (bytes_read < 0) {
            fprintf(stderr, "\ncpdirect: error reading '%s' at offset %lld: %s\n", src, off, strerror(errno));
            result = -1;
            break;
        }

        if (bytes_read < write_size) {
            memset(src_buf + bytes_read, 0, write_size - bytes_read);
        }

        if (hashes) {
            long long chunk_idx = off / opts->chunk_size;
            SHA256_CTX ctx;
            sha256_init(&ctx);
            sha256_update(&ctx, src_buf, curr_chunk);
            sha256_final(&ctx, hashes[chunk_idx]);
        }

        int corrupt_this = should_corrupt_once();
        if (corrupt_this) {
            src_buf[0] ^= 0xFF;
        }

        ssize_t bytes_written = pwrite(dest_fd, src_buf, write_size, off);

        if (corrupt_this) {
            src_buf[0] ^= 0xFF;
        }

        if (bytes_written != (ssize_t)write_size) {
            fprintf(stderr, "\ncpdirect: error writing to '%s' at offset %lld: %s\n", dest, off, strerror(errno));
            result = -1;
            break;
        }

        long long chunk_num = (off / opts->chunk_size) + 1;
        off += curr_chunk;
        if (progress) {
            progress->write_done_bytes += curr_chunk;
        }

        if (opts->verbose) {
            double now = get_monotonic_time();
            int percent = (off >= file_size) ? 100 : (int)((double)off * 100.0 / (double)file_size);
            double file_eta = compute_file_eta(off, file_size, now - pass1_start);
            print_progress(src, dest, 0, chunk_num, total_chunks, percent, file_eta, progress, now, 0.0);
        }
    }

    if (result != 0) {
        progress_skip_bytes(progress, file_size - off, opts->check_hash ? file_size : 0);
    }

    if (opts->verbose && result == 0) {
        printf("\n");
    }

    // --- Apply ftruncate & preserve attributes ---
    if (result == 0) {
        if (ftruncate(dest_fd, file_size) < 0) {
            fprintf(stderr, "cpdirect: warning: ftruncate failed on '%s': %s\n", dest, strerror(errno));
        }
    }

    if (result == 0 && opts->preserve_attrs) {
        if (fchmod(dest_fd, src_stat.st_mode & 07777) < 0) {
            fprintf(stderr, "cpdirect: warning: failed to preserve permissions of '%s': %s\n", dest, strerror(errno));
        }
        if (fchown(dest_fd, src_stat.st_uid, src_stat.st_gid) < 0) {
            if (errno != EPERM) {
                fprintf(stderr, "cpdirect: warning: failed to preserve owner/group of '%s': %s\n", dest, strerror(errno));
            }
        }
        struct timespec times[2];
        times[0] = src_stat.st_atim;
        times[1] = src_stat.st_mtim;
        if (futimens(dest_fd, times) < 0) {
            fprintf(stderr, "cpdirect: warning: failed to preserve timestamps of '%s': %s\n", dest, strerror(errno));
        }
    }

    // --- Call fsync to flush physical hardware write caches ---
    if (result == 0) {
        if (fsync(dest_fd) < 0) {
            fprintf(stderr, "cpdirect: warning: fsync failed on '%s': %s\n", dest, strerror(errno));
        }
    }

    // --- PASS 2: Reread and Verify ---
    if (result == 0 && hashes && file_size > 0) {
        double pass2_start = opts->verbose ? get_monotonic_time() : 0.0;
        if (opts->verbose) {
            print_progress(src, dest, 1, 1, total_chunks, 0, -1.0, progress, pass2_start, 0.0);
        }
        off = 0;
        while (off < file_size) {
            long long rem = file_size - off;
            long long curr_chunk = (rem > opts->chunk_size) ? opts->chunk_size : rem;
            long long write_size = ((curr_chunk + 4095) / 4096) * 4096;
            long long chunk_idx = off / opts->chunk_size;

            ssize_t bytes_reread = pread(dest_fd, dest_buf, write_size, off);
            if (bytes_reread < 0) {
                fprintf(stderr, "\ncpdirect: error rereading from '%s' at offset %lld: %s\n", dest, off, strerror(errno));
                result = -1;
                break;
            }

            uint8_t dest_hash[32];
            SHA256_CTX ctx;
            sha256_init(&ctx);
            sha256_update(&ctx, dest_buf, curr_chunk);
            sha256_final(&ctx, dest_hash);

            if (memcmp(hashes[chunk_idx], dest_hash, 32) != 0) {
                if (opts->correct_errors) {
                    int corrected = 0;
                    int retries = 0;
                    int max_retries = 5;
                    while (retries < max_retries) {
                        retries++;
                        if (opts->verbose) {
                            fprintf(stderr, "\ncpdirect: hash mismatch in '%s' at offset %lld. Rereading from source and retrying write (attempt %d/%d)...\n", 
                                    dest, off, retries, max_retries);
                        }

                        ssize_t bytes_read_src = pread(src_fd, src_buf, write_size, off);
                        if (bytes_read_src < 0) {
                            fprintf(stderr, "cpdirect: error rereading source '%s' at offset %lld during correction: %s\n", src, off, strerror(errno));
                            break;
                        }
                        if (bytes_read_src < write_size) {
                            memset(src_buf + bytes_read_src, 0, write_size - bytes_read_src);
                        }

                        ssize_t bytes_written = pwrite(dest_fd, src_buf, write_size, off);
                        if (bytes_written != (ssize_t)write_size) {
                            fprintf(stderr, "cpdirect: error writing to '%s' at offset %lld during correction: %s\n", dest, off, strerror(errno));
                            break;
                        }

                        if (fsync(dest_fd) < 0) {
                            fprintf(stderr, "cpdirect: warning: fsync failed during correction on '%s': %s\n", dest, strerror(errno));
                        }

                        ssize_t bytes_reread2 = pread(dest_fd, dest_buf, write_size, off);
                        if (bytes_reread2 < 0) {
                            fprintf(stderr, "cpdirect: error rereading destination '%s' at offset %lld during correction: %s\n", dest, off, strerror(errno));
                            break;
                        }

                        uint8_t dest_hash2[32];
                        sha256_init(&ctx);
                        sha256_update(&ctx, dest_buf, curr_chunk);
                        sha256_final(&ctx, dest_hash2);

                        if (memcmp(hashes[chunk_idx], dest_hash2, 32) == 0) {
                            corrected = 1;
                            break;
                        }
                    }
                    if (!corrected) {
                        fprintf(stderr, "\ncpdirect: hash mismatch in '%s' at offset %lld. Correction failed after %d attempts.\n", dest, off, max_retries);
                        result = -1;
                        break;
                    }
                } else {
                    fprintf(stderr, "\ncpdirect: hash mismatch in '%s' at offset %lld. Verification failed.\n", dest, off);
                    result = -1;
                    break;
                }
            }

            off += curr_chunk;
            if (progress) {
                progress->verify_done_bytes += curr_chunk;
            }
            if (opts->verbose) {
                double now = get_monotonic_time();
                double curr_pass2_elapsed = now - pass2_start;
                int percent = (off >= file_size) ? 100 : (int)((double)off * 100.0 / (double)file_size);
                double file_eta = compute_file_eta(off, file_size, curr_pass2_elapsed);
                print_progress(src, dest, 1, chunk_idx + 1, total_chunks, percent, file_eta, progress, now, curr_pass2_elapsed);
            }
        }

        if (progress && opts->verbose) {
            progress->verify_elapsed_sec += (get_monotonic_time() - pass2_start);
        }
        if (result != 0) {
            progress_skip_bytes(progress, 0, file_size - off);
        }

        if (opts->verbose && result == 0) {
            printf("\n");
        }
    }

    if (hashes) free(hashes);

    free(src_buf);
    if (dest_buf) free(dest_buf);
    close(src_fd);
    close(dest_fd);

    g_current_dest = NULL;
    return result;
}

int copy_recursive(const char *src, const char *dest, const Options *opts, ProgressState *progress) {
    struct stat src_stat;
    if (lstat(src, &src_stat) < 0) {
        fprintf(stderr, "cpdirect: cannot stat '%s': %s\n", src, strerror(errno));
        return -1;
    }

    if (S_ISDIR(src_stat.st_mode)) {
        struct stat dest_stat;
        int dest_exists = (stat(dest, &dest_stat) == 0);
        if (dest_exists) {
            if (!S_ISDIR(dest_stat.st_mode)) {
                fprintf(stderr, "cpdirect: cannot overwrite non-directory '%s' with directory '%s'\n", dest, src);
                if (progress) {
                    ProgressState sub = {0};
                    scan_path(src, opts, &sub);
                    progress_skip_bytes(progress, sub.total_write_bytes, sub.total_verify_bytes);
                }
                return -1;
            }
        } else {
            if (mkdir(dest, src_stat.st_mode) < 0) {
                fprintf(stderr, "cpdirect: cannot create directory '%s': %s\n", dest, strerror(errno));
                if (progress) {
                    ProgressState sub = {0};
                    scan_path(src, opts, &sub);
                    progress_skip_bytes(progress, sub.total_write_bytes, sub.total_verify_bytes);
                }
                return -1;
            }
        }

        DIR *dir = opendir(src);
        if (!dir) {
            fprintf(stderr, "cpdirect: cannot open directory '%s': %s\n", src, strerror(errno));
            if (progress) {
                ProgressState sub = {0};
                scan_path(src, opts, &sub);
                progress_skip_bytes(progress, sub.total_write_bytes, sub.total_verify_bytes);
            }
            return -1;
        }

        struct dirent *entry;
        int result = 0;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }

            char next_src[8192];
            char next_dest[8192];
            snprintf(next_src, sizeof(next_src), "%s/%s", src, entry->d_name);
            snprintf(next_dest, sizeof(next_dest), "%s/%s", dest, entry->d_name);

            if (copy_recursive(next_src, next_dest, opts, progress) < 0) {
                result = -1;
            }
        }
        closedir(dir);

        if (opts->preserve_attrs) {
            if (chmod(dest, src_stat.st_mode & 07777) < 0) {
                fprintf(stderr, "cpdirect: warning: failed to preserve directory permissions of '%s': %s\n", dest, strerror(errno));
            }
            if (chown(dest, src_stat.st_uid, src_stat.st_gid) < 0 && errno != EPERM) {
                fprintf(stderr, "cpdirect: warning: failed to preserve directory owner of '%s': %s\n", dest, strerror(errno));
            }
            struct timespec times[2];
            times[0] = src_stat.st_atim;
            times[1] = src_stat.st_mtim;
            if (utimensat(AT_FDCWD, dest, times, 0) < 0) {
                fprintf(stderr, "cpdirect: warning: failed to preserve directory timestamps of '%s': %s\n", dest, strerror(errno));
            }
        }
        return result;
    } else {
        return copy_file(src, dest, opts, progress);
    }
}

int main(int argc, char *argv[]) {
    struct sigaction sa;
    sa.sa_handler = sigint_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) < 0) {
        fprintf(stderr, "cpdirect: warning: failed to setup signal handler: %s\n", strerror(errno));
    }

    int opt;
    Options opts = {
        .chunk_size = 2 * 1024 * 1024,
        .check_hash = 0,
        .correct_errors = 0,
        .verbose = 0,
        .preserve_attrs = 0,
        .recursive = 0
    };

    while ((opt = getopt(argc, argv, "b:cCivar")) != -1) {
        switch (opt) {
            case 'b': {
                long long parsed = parse_size(optarg);
                if (parsed <= 0) {
                    fprintf(stderr, "cpdirect: invalid chunk size '%s'\n", optarg);
                    return 1;
                }
                opts.chunk_size = parsed;
                break;
            }
            case 'c':
                opts.check_hash = 1;
                break;
            case 'C':
                opts.correct_errors = 1;
                break;
            case 'v':
                opts.verbose = 1;
                break;
            case 'a':
                opts.preserve_attrs = 1;
                break;
            case 'r':
                opts.recursive = 1;
                break;
            default:
                fprintf(stderr, "Usage: cpdirect [-b chunk_size] [-c] [-C] [-v] [-a] [-r] source_file... dest\n");
                return 1;
        }
    }

    if (opts.correct_errors) {
        opts.check_hash = 1;
    }

    if (opts.chunk_size % 4096 != 0) {
        long long rounded = ((opts.chunk_size + 4095) / 4096) * 4096;
        if (opts.verbose) {
            fprintf(stderr, "cpdirect: chunk size %lld is not a multiple of 4096. Rounding up to %lld.\n", opts.chunk_size, rounded);
        }
        opts.chunk_size = rounded;
    }

    int num_sources = argc - optind - 1;
    if (num_sources < 1) {
        fprintf(stderr, "cpdirect: missing destination operand\n");
        fprintf(stderr, "Usage: cpdirect [-b chunk_size] [-c] [-C] [-v] [-a] [-r] source_file... dest\n");
        return 1;
    }

    char *dest = argv[argc - 1];
    strip_trailing_slashes(dest);

    struct stat dest_stat;
    int dest_exists = (stat(dest, &dest_stat) == 0);
    int dest_is_dir = dest_exists && S_ISDIR(dest_stat.st_mode);

    if (num_sources > 1 && !dest_is_dir) {
        fprintf(stderr, "cpdirect: target '%s' is not a directory\n", dest);
        return 1;
    }

    for (int i = 0; i < num_sources; ++i) {
        strip_trailing_slashes(argv[optind + i]);
    }

    ProgressState progress = {0};
    if (opts.verbose) {
        progress.is_tty = isatty(STDOUT_FILENO);
        for (int i = 0; i < num_sources; ++i) {
            scan_path(argv[optind + i], &opts, &progress);
        }
        progress.overall_start_time = get_monotonic_time();
    }

    ProgressState *prog_ptr = opts.verbose ? &progress : NULL;
    int exit_code = 0;
    for (int i = 0; i < num_sources; ++i) {
        char *src = argv[optind + i];

        char dest_path[8192];
        if (dest_is_dir) {
            char *last_slash = strrchr(src, '/');
            char *src_base = last_slash ? last_slash + 1 : src;
            snprintf(dest_path, sizeof(dest_path), "%s/%s", dest, src_base);
        } else {
            snprintf(dest_path, sizeof(dest_path), "%s", dest);
        }

        int res;
        if (opts.recursive) {
            res = copy_recursive(src, dest_path, &opts, prog_ptr);
        } else {
            res = copy_file(src, dest_path, &opts, prog_ptr);
        }

        if (res < 0) {
            exit_code = 1;
        }
    }

    return exit_code;
}
