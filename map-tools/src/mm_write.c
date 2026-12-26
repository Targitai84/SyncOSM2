/* mapmaker: writing .smi / .smr files (header, blocks, directory) */
#include "mm.h"
#include <zlib.h>
#ifdef _WIN32
int _mkdir(const char *path);
#else
#include <sys/stat.h>
#endif

struct smfile {
    FILE        *f;
    char         path[600];
    int          ftype;
    uint64_t     key;
    sm_dirent_t *dir;
    size_t       ndir, dircap;
    uint64_t     pos;
    uint8_t     *z;
    size_t       zcap;
};

void make_dir(const char *path)
{
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0777);
#endif
}

uint32_t mm_crc32(const void *p, size_t n) { return (uint32_t)crc32(0L, (const Bytef *)p, (uInt)n); }

int mm_inflate(const uint8_t *in, size_t n, uint8_t *out, size_t outn)
{
    z_stream zs;
    int rc;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, -15) != Z_OK) return -1;
    zs.next_in = (Bytef *)in; zs.avail_in = (uInt)n;
    zs.next_out = out; zs.avail_out = (uInt)outn;
    rc = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    return rc == Z_STREAM_END && zs.total_out == outn ? 0 : -1;
}

smfile_t *smf_open(const char *path, int ftype, uint64_t key)
{
    smfile_t *f = (smfile_t *)xcalloc(1, sizeof(smfile_t));
    sm_header_t h;
    f->f = fopen(path, "wb");
    if (!f->f) die("cannot write %s", path);
    snprintf(f->path, sizeof(f->path), "%s", path);
    f->ftype = ftype;
    f->key = key;
    memset(&h, 0, sizeof(h));
    fwrite(&h, sizeof(h), 1, f->f);             /* written for real at the end */
    f->pos = sizeof(h);
    return f;
}

void smf_put(smfile_t *f, int kind, uint64_t key, const buf_t *b)
{
    sm_dirent_t *d;
    size_t zn;
    if (!b->n) return;
    GROW(f->z, b->n + b->n / 8 + 1024, f->zcap, 65536);
    zn = mm_deflate(b->p, b->n, f->z, f->zcap);
    GROW(f->dir, f->ndir, f->dircap, 256);
    d = &f->dir[f->ndir++];
    memset(d, 0, sizeof(*d));
    d->kind = (uint32_t)kind;
    d->key = key;
    d->off = (uint32_t)f->pos;
    d->usize = (uint32_t)b->n;
    d->crc = mm_crc32(b->p, b->n);
    if (zn && zn < b->n) {
        d->method = 8;
        d->csize = (uint32_t)zn;
        if (fwrite(f->z, 1, zn, f->f) != zn) die("cannot write %s (disk full?)", f->path);
    } else {
        d->method = 0;
        d->csize = (uint32_t)b->n;
        if (fwrite(b->p, 1, b->n, f->f) != b->n) die("cannot write %s (disk full?)", f->path);
    }
    f->pos += d->csize;
    if (f->pos > 0xF0000000u) die("%s is too big (a region over 3.75 GB)", f->path);
}

static int cmp_dir(const void *a, const void *b)
{
    const sm_dirent_t *x = (const sm_dirent_t *)a, *y = (const sm_dirent_t *)b;
    if (x->kind != y->kind) return x->kind < y->kind ? -1 : 1;
    return x->key < y->key ? -1 : x->key > y->key;
}

uint32_t smf_close(smfile_t *f, const int32_t *bbox)
{
    sm_header_t h;
    uint32_t size;
    qsort(f->dir, f->ndir, sizeof(sm_dirent_t), cmp_dir);
    memset(&h, 0, sizeof(h));
    h.magic = SM_MAGIC;
    h.version = SM_VERSION;
    h.ftype = (uint32_t)f->ftype;
    h.nblocks = (uint32_t)f->ndir;
    h.key = f->key;
    if (bbox) memcpy(h.bbox, bbox, sizeof(h.bbox));
    h.dir_off = (uint32_t)f->pos;
    h.created = (uint32_t)time(NULL);
    if (fwrite(f->dir, sizeof(sm_dirent_t), f->ndir, f->f) != f->ndir) die("cannot write %s", f->path);
    size = (uint32_t)(f->pos + f->ndir * sizeof(sm_dirent_t));
    fseek(f->f, 0, SEEK_SET);
    fwrite(&h, sizeof(h), 1, f->f);
    if (fclose(f->f) != 0) die("cannot write %s (disk full?)", f->path);
    xfree(f->dir); xfree(f->z); xfree(f);
    return size;
}
