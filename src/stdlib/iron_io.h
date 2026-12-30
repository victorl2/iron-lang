#ifndef IRON_IO_H
#define IRON_IO_H

#include <stdint.h>
#include <stdbool.h>
#include "runtime/iron_runtime.h"

/* The C side of stdlib/io.iron. An operation that can fail leaves the
 * reason in this thread's last file error (runtime/iron_os.c); io.iron
 * reads it and returns a Result with an IOError (#1868). */

#ifdef IRON_IO_GENERATED_OBJECTS
typedef struct Iron_FileInfo Iron_FileInfo;
#else
typedef struct Iron_FileInfo {
    bool exists;
    bool is_file;
    bool is_dir;
    int64_t size;
    int64_t modified_unix;
} Iron_FileInfo;
#endif

/* ── Whole files ─────────────────────────────────────────────────────────── */
Iron_String           Iron_io__read(Iron_String path, int64_t max_bytes);
Iron_String           Iron_io__read_range(Iron_String path, int64_t offset, int64_t max_bytes);
Iron_List_Iron_String Iron_io__read_lines(Iron_String path);
int64_t               Iron_io__write(Iron_String path, Iron_String content);
int64_t               Iron_io__append(Iron_String path, Iron_String content);
int64_t               Iron_io__copy(Iron_String source, Iron_String destination, bool overwrite);
int64_t               Iron_io__move(Iron_String source, Iron_String destination, bool overwrite);
bool                  Iron_io__error_on_destination(void);
int64_t               Iron_io__replace(Iron_String path, Iron_String content, bool durable);

/* ── File system ─────────────────────────────────────────────────────────── */
bool          Iron_io_file_exists(Iron_String path);
bool          Iron_io_is_dir(Iron_String path);
Iron_FileInfo Iron_io__info(Iron_String path);
int64_t       Iron_io__make_dir(Iron_String path, bool parents);
int64_t       Iron_io__remove(Iron_String path);
int64_t       Iron_io__remove_dir_all(Iron_String path);
Iron_List_Iron_String Iron_io__list(Iron_String path);

/* ── Paths ───────────────────────────────────────────────────────────────── */
Iron_String Iron_io_basename(Iron_String path);
Iron_String Iron_io_dirname(Iron_String path);
Iron_String Iron_io_join_path(Iron_String a, Iron_String b);
Iron_String Iron_io_extension(Iron_String path);

/* ── Standard streams ────────────────────────────────────────────────────── */
Iron_String Iron_io__read_line(void);
bool        Iron_io__input_ended(void);
int64_t     Iron_io__write_stdout(Iron_String s);
int64_t     Iron_io__write_stderr(Iron_String s);

/* ── MappedFile (iron_io_map.h) ──────────────────────────────────────────── */
int64_t           Iron_mappedfile__open(Iron_String path, bool snapshot);
int64_t           Iron_mappedfile__size(int64_t file);
Iron_String       Iron_mappedfile__path(int64_t file);
Iron_View_uint8_t Iron_mappedfile__bytes(int64_t file);
int64_t           Iron_mappedfile__check(int64_t file);
int64_t           Iron_mappedfile__close(int64_t file);
void              Iron_mappedfile__advise(int64_t file, int64_t from, int64_t to, int64_t what);
void              Iron_mappedfile__release(int64_t file);

#endif /* IRON_IO_H */
