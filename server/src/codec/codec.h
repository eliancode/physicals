// Compression, archives and pictures. All input is hostile: every decoder takes a limit on what it may produce and
// fails cleanly on damaged data. err->kind is one of CodecErr.
#pragma once
#include "base/base.h"

typedef enum CodecErr { CODEC_DAMAGED = 1, CODEC_TOO_BIG, CODEC_UNSUPPORTED, CODEC_IO } CodecErr;

// ---- whole buffers --------------------------------------------------------------------------------------------------
bool inflate_raw(Arena *a, Str in, size_t max_out, Str *out, Err *err);  // DEFLATE without a wrapper
bool inflate_zlib(Arena *a, Str in, size_t max_out, Str *out, Err *err); // checks the Adler-32
Str deflate_raw(Arena *a, Str in); // dynamic Huffman codes with lazy matching; about zlib level 6
Str deflate_zlib(Arena *a, Str in);

// ---- streams, for archives that do not fit in memory ----------------------------------------------------------------
// A Reader gives bytes until it returns 0 (the end) or -1 (see err). Readers stack: file -> zstd -> tar.
typedef struct Reader {
    ptrdiff_t (*read)(struct Reader *r, void *buf, size_t len);
    Err err;
} Reader;
Reader *reader_file(Arena *a, int fd, uint64_t offset,
                    uint64_t len); // pread, so several can share one fd; does not close it
Reader *reader_mem(Arena *a, Str data);
Reader *reader_inflate(Arena *a, Reader *in); // raw DEFLATE
Reader *reader_gzip(Arena *a, Reader *in);    // several members too; checks the CRC
Reader *reader_zstd(Arena *a,
                    Reader *in); // several frames, skippable frames, checksums; windows up to 128 MiB. No dictionaries
Reader *reader_bzip2(Arena *a, Reader *in); // several streams; checks the CRCs
bool reader_all(Arena *a, Reader *r, size_t max_out, Str *out, Err *err);

// ---- tar ------------------------------------------------------------------------------------------------------------
typedef enum TarKind { TAR_FILE, TAR_DIR, TAR_SYMLINK, TAR_HARDLINK, TAR_OTHER } TarKind;
typedef struct TarEntry {
    TarKind kind;
    Str path, link; // as written in the archive: check them before use
    uint64_t size;
    uint32_t mode;
    int64_t mtime;
} TarEntry;
typedef struct Tar Tar;
Tar *tar_open(Arena *a, Reader *in);               // ustar, GNU long names and pax headers
int tar_next(Tar *t, TarEntry *out, Err *err);     // 1: an entry, 0: the end, -1: an error. Skips unread data
ptrdiff_t tar_read(Tar *t, void *buf, size_t len); // the current file's data
// Unpacks everything below `dest`. Refuses absolute paths, "..", and links that point outside.
bool tar_extract(Arena *a, Reader *in, Str dest, Err *err);

// ---- zip ------------------------------------------------------------------------------------------------------------
typedef struct ZipEntry {
    Str name;
    uint64_t size, packed, header; // sizes, and the offset of the local header
    uint32_t crc;
    uint16_t method; // 0 stored, 8 deflate
    uint32_t mode;   // Unix mode bits, or 0
} ZipEntry;
typedef struct Zip {
    int fd;
    Str data;
    LIST(ZipEntry) entries;
} Zip;
bool zip_open(Arena *a, Str data, Zip *out, Err *err);  // in memory. Zip64 is read
bool zip_open_fd(Arena *a, int fd, Zip *out, Err *err); // from a file, which stays open
const ZipEntry *zip_find(const Zip *z, Str name);
Reader *zip_reader(Arena *a, const Zip *z, const ZipEntry *e); // checks size and CRC at the end; null when unsupported
bool zip_read(Arena *a, const Zip *z, const ZipEntry *e, size_t max_out, Str *out, Err *err);
typedef struct ZipWriter ZipWriter;
ZipWriter *zip_writer(Arena *a, Buf *out);
void zip_add(ZipWriter *w, Str name, Str data, bool compress);
void zip_finish(ZipWriter *w);

// ---- pictures -------------------------------------------------------------------------------------------------------
typedef struct Image {
    uint32_t width, height;
    int channels;
    uint8_t *pixels;
} Image; // 8 bits, rows from the top
bool png_decode(Arena *a, Str data, size_t max_pixels, Image *out,
                Err *err);                  // every colour type and depth, interlaced too; gives 3 or 4 channels
Str png_encode(Arena *a, const Image *img); // 1, 3 or 4 channels, filtered and compressed
Str png_encode_palette(Arena *a, const Image *img, int colors); // reduced to at most `colors` (median cut)
bool jpeg_size(Str data, uint32_t *width, uint32_t *height);    // from the headers only
