#include <file_system/ipo_fs.h>
#include <string.h>
#include <stdio.h>
#include <memory/kmalloc.h>
#include <kernel/terminal.h>

char *fs_make_absolute_path(const char *path, const char *base) {
    if (!path) return NULL;

    const char *cwd = base;
    if (!cwd || cwd[0] == '\0') {
        cwd = terminal_get_cwd();
        if (!cwd || cwd[0] == '\0') cwd = "/";
    }

    if (path[0] == '~' && (path[1] == '\0' || path[1] == '/')) {
        path++;
        if (path[0] == '\0') path = "/";
    }

    size_t path_len = strlen(path);
    size_t cwd_len = (path[0] == '/') ? 0u : strlen(cwd);
    if (cwd_len > SIZE_MAX - 2u || path_len > SIZE_MAX - cwd_len - 2u) return NULL;
    size_t combined_size = cwd_len + path_len + 2u;
    size_t result_size = combined_size;

    char *combined = (char *)kmalloc(combined_size);
    char *result = (char *)kmalloc(result_size);
    if (!combined || !result) {
        if (combined) kfree(combined);
        if (result) kfree(result);
        return NULL;
    }

    if (path[0] == '/') {
        memcpy(combined, path, path_len + 1u);
    } else if (strcmp(cwd, "/") == 0) {
        snprintf(combined, combined_size, "/%s", path);
    } else {
        snprintf(combined, combined_size, "%s/%s", cwd, path);
    }

    if (!fs_canonicalize(combined, result, result_size)) {
        kfree(combined);
        kfree(result);
        return NULL;
    }
    kfree(combined);
    return result;
}

static const char *find_next_sep(const char *p) {
    if (!p) return NULL;
    while (*p) {
        if (p[0] == '\\' && p[1] == '/') {
            p += 2;
            continue;
        }
        if (*p == '/') return p;
        p++;
    }
    return NULL;
}

const char *fs_path_find_last_sep(const char *path) {
    if (!path) return NULL;
    const char *last = NULL;
    for (const char *p = path; *p != '\0'; ) {
        if (p[0] == '\\' && p[1] == '/') {
            p += 2;
            continue;
        }
        if (*p == '/') {
            last = p;
        }
        p++;
    }
    return last;
}

static size_t unescape_component(const char *src, size_t len, char *dst) {
    size_t out_len = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\\' && (i + 1u) < len && src[i + 1u] == '/') {
            dst[out_len++] = '/';
            i++;
        } else {
            dst[out_len++] = src[i];
        }
    }
    dst[out_len] = '\0';
    return out_len;
}

int path_resolve(const char *path, uint64_t *out_inode) {
    if (!path || !out_inode) {
        printf("path_resolve: invalid args\n");
        return -1;
    }

    char *tmp = fs_make_absolute_path(path, NULL);
    if (!tmp) return -1;
    if (strcmp(tmp, "/") == 0) {
        kfree(tmp);
        *out_inode = 1;
        return 0;
    }

    uint64_t cur = 1;
    const char *p = tmp + 1; /* skip leading slash */
    char *token = NULL;
    size_t token_cap = 0;

    while (*p) {
        const char *slash = find_next_sep(p);
        size_t len = slash ? (size_t)(slash - p) : strlen(p);

        if (len + 1u > token_cap) {
            size_t new_cap = token_cap ? token_cap : 128u;
            while (new_cap < len + 1u) {
                if (new_cap > SIZE_MAX / 2u) { new_cap = len + 1u; break; }
                new_cap *= 2u;
            }
            char *nb = (char *)krealloc(token, new_cap);
            if (!nb) {
                kfree(token);
                kfree(tmp);
                return -1;
            }
            token = nb;
            token_cap = new_cap;
        }
        unescape_component(p, len, token);

        struct ipo_dir_entry de;
        if (dir_find_entry(cur, token, &de, NULL) < 0) {
            kfree(token);
            kfree(tmp);
            return -1;
        }

        cur = dir_entry_get_inode(&de);
        if (!slash) break;
        p = slash + 1;
    }

    kfree(token);
    kfree(tmp);
    *out_inode = cur;
    return 0;
}

bool fs_canonicalize(const char *in, char *out, size_t out_size) {
    if (!in || !out || out_size == 0) return false;
    if (in[0] == '\0') {
        if (out_size > 1) {
            out[0] = '/';
            out[1] = '\0';
            return true;
        } else {
            out[0] = '\0';
            return false;
        }
    }

    size_t token_cap = 32;
    const char **token_ptrs = (const char **)kmalloc(token_cap * sizeof(const char *));
    size_t *token_lens = (size_t *)kmalloc(token_cap * sizeof(size_t));
    if (!token_ptrs || !token_lens) {
        if (token_ptrs) kfree((void *)token_ptrs);
        if (token_lens) kfree(token_lens);
        return false;
    }
    size_t tcount = 0;

    const char *c = in;
    while (*c) {
        while (*c == '/') c++;
        if (!*c) break;
        const char *tstart = c;
        while (*c) {
            if (c[0] == '\\' && c[1] == '/') {
                c += 2;
                continue;
            }
            if (*c == '/') break;
            c++;
        }
        size_t tlen = (size_t)(c - tstart);
        if (tlen == 0) continue;

        if (tlen == 1 && tstart[0] == '.') {
            continue;
        }
        if (tlen == 2 && tstart[0] == '.' && tstart[1] == '.') {
            if (tcount > 0) tcount--;
            continue;
        }

        if (tcount >= token_cap) {
            if (token_cap > SIZE_MAX / 2u || token_cap > (SIZE_MAX / sizeof(const char *)) / 2u) {
                kfree((void *)token_ptrs);
                kfree(token_lens);
                return false;
            }
            size_t new_cap = token_cap * 2u;
            const char **new_ptrs = (const char **)krealloc((void *)token_ptrs, new_cap * sizeof(const char *));
            if (!new_ptrs) {
                kfree((void *)token_ptrs);
                kfree(token_lens);
                return false;
            }
            token_ptrs = new_ptrs;
            size_t *new_lens = (size_t *)krealloc(token_lens, new_cap * sizeof(size_t));
            if (!new_lens) {
                kfree((void *)token_ptrs);
                kfree(token_lens);
                return false;
            }
            token_lens = new_lens;
            token_cap = new_cap;
        }

        token_ptrs[tcount] = tstart;
        token_lens[tcount] = tlen;
        tcount++;
    }

    if (tcount == 0) {
        kfree((void *)token_ptrs);
        kfree(token_lens);
        if (out_size < 2) {
            if (out_size > 0) out[0] = '\0';
            return false;
        }
        out[0] = '/';
        out[1] = '\0';
        return true;
    }

    size_t pos = 0;
    for (size_t i = 0; i < tcount; i++) {
        if (pos >= out_size - 1u || token_lens[i] >= out_size - pos - 1u) {
            kfree((void *)token_ptrs);
            kfree(token_lens);
            if (out_size > 0) out[0] = '\0';
            return false;
        }
        out[pos++] = '/';
        memcpy(out + pos, token_ptrs[i], token_lens[i]);
        pos += token_lens[i];
    }
    out[pos] = '\0';

    kfree((void *)token_ptrs);
    kfree(token_lens);
    return true;
}

int path_resolve_parent_alloc(const char *path, uint64_t *out_parent_inode, char **out_name) {
    if (!path || !out_parent_inode || !out_name) {
        printf("path_resolve_parent: invalid args\n");
        return -1;
    }
    *out_name = NULL;

    char *tmp = fs_make_absolute_path(path, NULL);
    if (!tmp) return -1;
    size_t buf_size = strlen(tmp) + 1u;
    if (strcmp(tmp, "/") == 0) {
        kfree(tmp);
        return -1;
    }

    const char *r = fs_path_find_last_sep(tmp);
    if (!r) {
        kfree(tmp);
        return -1;
    }

    char *parent_path = (char *)kmalloc(buf_size);
    if (!parent_path) {
        kfree(tmp);
        return -1;
    }

    if (r == tmp) {
        strcpy(parent_path, "/");
    } else {
        size_t len = (size_t)(r - tmp);
        memcpy(parent_path, tmp, len);
        parent_path[len] = '\0';
    }

    const char *raw_name = r + 1;
    size_t raw_len = strlen(raw_name);
    if (raw_len == 0) {
        kfree(parent_path);
        kfree(tmp);
        return -1;
    }

    char *unescaped = (char *)kmalloc(raw_len + 1u);
    if (!unescaped) {
        kfree(parent_path);
        kfree(tmp);
        return -1;
    }
    size_t ulen = unescape_component(raw_name, raw_len, unescaped);
    if (ulen == 0) {
        kfree(unescaped);
        kfree(parent_path);
        kfree(tmp);
        return -1;
    }

    uint64_t pino;
    int res = path_resolve(parent_path, &pino);
    kfree(parent_path);
    kfree(tmp);

    if (res < 0) {
        kfree(unescaped);
        return -1;
    }
    *out_parent_inode = pino;
    *out_name = unescaped;
    return 0;
}

int path_resolve_parent(const char *path, uint64_t *out_parent_inode, char *out_name) {
    if (!path || !out_parent_inode || !out_name) {
        printf("path_resolve_parent: invalid args\n");
        return -1;
    }
    char *alloc_name = NULL;
    if (path_resolve_parent_alloc(path, out_parent_inode, &alloc_name) < 0 || !alloc_name) {
        return -1;
    }
    /* Bounded fallback copy for legacy callers lacking out_size (all in-tree callers use _alloc) */
    size_t len = strlen(alloc_name);
    if (len >= 256u) {
        kfree(alloc_name);
        return -1;
    }
    memcpy(out_name, alloc_name, len + 1u);
    kfree(alloc_name);
    return 0;
}
