#include "buffers.h"
#include "syntax.h"
#include <limits.h>
#include <unistd.h>
#include <sys/stat.h>

static bool resolve_path(const char* path, char* out, size_t outsz)
{
    char rtmp[PATH_MAX];
    char dir[PATH_MAX];
    char rdir[PATH_MAX];
    const char* slash;
    size_t rlen, blen;
    if (!path || !path[0] || outsz == 0u) return false;
    if (realpath(path, rtmp))
    {
        if (strlen(rtmp) >= outsz) return false;
        snprintf(out, outsz, "%s", rtmp);
        return true;
    }

    slash = strrchr(path, '/');
    if (slash)
    {
        size_t dlen = (size_t)(slash - path);
        if (dlen == 0u) dlen = 1u;
        if (dlen >= sizeof dir) return false;
        memcpy(dir, path, dlen);
        dir[dlen] = 0;
        if (realpath(dir, rdir))
        {
            const char* base = slash + 1;
            rlen = strlen(rdir);
            blen = strlen(base);
            if (rlen + 1u + blen + 1u > outsz) return false;
            if (strcmp(rdir, "/") == 0)
            {
                out[0] = '/';
                memcpy(out + 1u, base, blen + 1u);
            }
            else
            {
                memcpy(out, rdir, rlen);
                out[rlen] = '/';
                memcpy(out + rlen + 1u, base, blen + 1u);
            }
            return true;
        }
    }
    else
    {
        if (getcwd(rdir, sizeof rdir))
        {
            rlen = strlen(rdir);
            blen = strlen(path);
            if (rlen + 1u + blen + 1u > outsz) return false;
            memcpy(out, rdir, rlen);
            out[rlen] = '/';
            memcpy(out + rlen + 1u, path, blen + 1u);
            return true;
        }
    }
    return false;
}

static bool is_same_file(const char* p1, const char* p2)
{
    char r1[PATH_MAX], r2[PATH_MAX];
    struct stat st1, st2;
    if (!p1 || !p2 || !p1[0] || !p2[0]) return false;
    if (strcmp(p1, p2) == 0) return true;
    if (resolve_path(p1, r1, sizeof r1) && resolve_path(p2, r2, sizeof r2))
    {
        if (strcmp(r1, r2) == 0) return true;
    }
    if (stat(p1, &st1) == 0 && stat(p2, &st2) == 0)
        return (st1.st_dev == st2.st_dev && st1.st_ino == st2.st_ino);
    return false;
}

void bm_init(BufferManager* bm)
{
    memset(bm, 0, sizeof *bm);
}

void bm_destroy(BufferManager* bm)
{
    uint32_t i;
    for (i = 0u; i < bm->count; ++i)
    {
        if (bm->docs[i])
        {
            doc_destroy(bm->docs[i]);
            MU_FREE(bm->docs[i]);
        }
    }
    memset(bm, 0, sizeof *bm);
}

Document* bm_current(BufferManager* bm)
{
    if (bm->count == 0u) return NULL;
    return bm->docs[bm->current < bm->count ? bm->current : 0u];
}

Document* bm_open(BufferManager* bm, const char* path)
{
    uint32_t i;
    Document* d;
    for (i = 0u; i < bm->count; ++i)
        if (bm->docs[i] && is_same_file(bm->docs[i]->path, path))
        {
            bm->current = i;
            bm_touch_recent(bm, bm->docs[i]->path);
            return bm->docs[i];
        }
    if (bm->count >= QUILL_MAX_BUFFERS) return NULL;
    d = (Document*)MU_CALLOC(1u, sizeof *d);
    if (!d) return NULL;
    if (!doc_init(d, 64u << 20))
    {
        MU_FREE(d);
        return NULL;
    }
    if (path && path[0])
    {
        if (!doc_load_file(d, path))
        {
            /* Keep an empty buffer with the requested path. */
            snprintf(d->path, sizeof d->path, "%s", path);
            doc_attach_syntax(d, syntax_create_for_path(path));
        }
        bm_touch_recent(bm, path);
    }
    bm->docs[bm->count] = d;
    bm->current = bm->count;
    bm->count++;
    return d;
}

bool bm_switch(BufferManager* bm, uint32_t idx)
{
    if (idx >= bm->count) return false;
    bm->current = idx;
    return true;
}

bool bm_close(BufferManager* bm, uint32_t idx)
{
    uint32_t i;
    if (idx >= bm->count) return false;
    doc_destroy(bm->docs[idx]);
    MU_FREE(bm->docs[idx]);
    for (i = idx; i + 1u < bm->count; ++i)
        bm->docs[i] = bm->docs[i + 1u];
    bm->count--;
    if (bm->count == 0u) bm->current = 0u;
    else if (bm->current >= bm->count) bm->current = bm->count - 1u;
    return true;
}

void bm_touch_recent(BufferManager* bm, const char* path)
{
    uint32_t i, j;
    if (!path || !path[0]) return;
    for (i = 0u; i < bm->nrecent; ++i)
        if (strcmp(bm->recent[i], path) == 0) break;
    if (i == bm->nrecent)
    {
        if (bm->nrecent < QUILL_MAX_BUFFERS)
            bm->nrecent++;
        else
            i = QUILL_MAX_BUFFERS - 1u;
    }
    for (j = i; j > 0u; --j)
        memcpy(bm->recent[j], bm->recent[j - 1u], sizeof bm->recent[j]);
    snprintf(bm->recent[0], sizeof bm->recent[0], "%s", path);
}
