/* verify/sym_addr.c
 *
 * 用 PE 里自带的 DWARF 把地址还原成 file:line —— 没有 PDB 时的等价物。
 *
 * 为什么要自己写：本机没有 llvm-symbolizer / addr2line / LLDB，PDB 路线又要求
 * MSVC 工具链。但 .debug_line 里本来就存着"哪段机器码对应源码哪一行"的完整
 * 映射表，格式是公开规范。这个工具就是把那张表读出来。
 *
 * 只做一件事：RVA -> (源文件, 行号)。
 *   - 不联网、不依赖 dbghelp、不读 PDB、不调外部符号服务器
 *   - 只解析 DWARF v2-v4 的 .debug_line（zig 的 -gdwarf-4 落在这里）
 *   - 地址统一归一化成 RVA：DWARF 里是链接期 VA，减 ImageBase 后才和运行时对得上
 *
 * 用法：
 *   sym_addr.exe -exe <产物.exe> -rva <n> [<n> ...]
 *   sym_addr.exe -exe <产物.exe> -crash <crash.json>
 *   sym_addr.exe -exe <产物.exe> -stats
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winnt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

/* ============================ 小工具 ============================ */

static void die(const char *msg) {
    fprintf(stderr, "sym_addr: %s\n", msg);
    exit(2);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    return p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) die("out of memory");
    return q;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s);
    char *r = (char *)xmalloc(n + 1);
    memcpy(r, s, n + 1);
    return r;
}

static char *xstrndup(const char *s, size_t n) {
    char *r = (char *)xmalloc(n + 1);
    memcpy(r, s, n);
    r[n] = 0;
    return r;
}

/* ---------- LEB128 ---------- */

static uint64_t rd_uleb(const uint8_t **pp) {
    const uint8_t *p = *pp;
    uint64_t r = 0;
    int shift = 0;
    for (;;) {
        uint8_t b = *p++;
        r |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) break;
        shift += 7;
        if (shift > 63) break;
    }
    *pp = p;
    return r;
}

static int64_t rd_sleb(const uint8_t **pp) {
    const uint8_t *p = *pp;
    int64_t r = 0;
    int shift = 0;
    uint8_t b;
    do {
        b = *p++;
        r |= (int64_t)(b & 0x7F) << shift;
        shift += 7;
    } while ((b & 0x80) && shift < 64);
    if (shift < 64 && (b & 0x40)) r |= -((int64_t)1 << shift);
    *pp = p;
    return r;
}

static uint32_t rd_u32(const uint8_t **pp) {
    const uint8_t *p = *pp;
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    *pp = p + 4;
    return v;
}

/* ============================ PE ============================ */

typedef struct {
    uint8_t              *data;
    size_t                size;
    IMAGE_NT_HEADERS64   *nt;
    IMAGE_SECTION_HEADER *sec;
    int                   nsec;
    uint64_t              image_base;
    uint32_t              size_of_image;
} pe_t;

static void pe_load(pe_t *pe, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) die("打不开产物文件");
    if (fseek(f, 0, SEEK_END) != 0) die("seek 失败");
    long sz = ftell(f);
    if (sz <= 0) die("产物是空的");
    rewind(f);
    pe->data = (uint8_t *)xmalloc((size_t)sz);
    if (fread(pe->data, 1, (size_t)sz, f) != (size_t)sz) die("读文件失败");
    fclose(f);
    pe->size = (size_t)sz;

    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)pe->data;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) die("不是 PE（MZ 签名不对）");
    if (dos->e_lfanew <= 0 || (size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > pe->size)
        die("PE 头越界");

    pe->nt = (IMAGE_NT_HEADERS64 *)(pe->data + dos->e_lfanew);
    if (pe->nt->Signature != IMAGE_NT_SIGNATURE) die("NT 签名不对");
    if (pe->nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        die("只支持 PE32+（x86-64）");

    pe->image_base    = pe->nt->OptionalHeader.ImageBase;
    pe->size_of_image = pe->nt->OptionalHeader.SizeOfImage;

    pe->sec  = IMAGE_FIRST_SECTION(pe->nt);
    pe->nsec = pe->nt->FileHeader.NumberOfSections;
    if (pe->nsec <= 0 || pe->nsec > 96) die("节数量异常");
}

/* 节名最长 8 字节；超长的走 COFF string table，表现为 "/<十进制偏移>"。
 * 必须解出全名，否则 .debug_line / .debug_abbrev 这种 11+ 字符的名字永远匹配不上。 */
static const char *pe_secname(pe_t *pe, IMAGE_SECTION_HEADER *sh, char *tmp, size_t tmp_n) {
    if (sh->Name[0] == '/') {
        unsigned long off = strtoul((const char *)sh->Name + 1, NULL, 10);
        size_t st = (size_t)pe->nt->FileHeader.PointerToSymbolTable
                  + (size_t)pe->nt->FileHeader.NumberOfSymbols * 18;
        if (st + 4 <= pe->size && st + off < pe->size) {
            const char *s = (const char *)pe->data + st + off;
            size_t n = 0;
            while (st + off + n < pe->size && s[n] && n + 1 < tmp_n) { tmp[n] = s[n]; n++; }
            tmp[n] = 0;
            return tmp;
        }
        return NULL;
    }
    memcpy(tmp, sh->Name, 8);
    tmp[8] = 0;
    if (tmp_n <= 8) { tmp[tmp_n - 1] = 0; return tmp; }
    return tmp;
}

static uint8_t *pe_section(pe_t *pe, const char *want, size_t *out_size) {
    char nm[64];
    for (int i = 0; i < pe->nsec; i++) {
        const char *n = pe_secname(pe, &pe->sec[i], nm, sizeof(nm));
        if (!n) continue;
        if (strcmp(n, want) == 0) {
            size_t off = (size_t)pe->sec[i].PointerToRawData;
            size_t sz  = (size_t)pe->sec[i].SizeOfRawData;
            if (off + sz > pe->size) { if (off >= pe->size) return NULL; sz = pe->size - off; }
            if (out_size) *out_size = sz;
            return pe->data + off;
        }
    }
    return NULL;
}

/* ============================ 行表 ============================ */

typedef struct {
    uint64_t addr;   /* 已归一化成 RVA */
    uint32_t file;   /* 路径池索引 */
    uint32_t line;
    uint8_t  end;    /* 1 = 该 sequence 结束标记 */
} row_t;

typedef struct {
    row_t  *rows;  size_t n, cap;
    char  **paths; size_t np, capp;
    int     units, skipped_units;
} sym_t;

static void sym_init(sym_t *s) { memset(s, 0, sizeof(*s)); }

static uint32_t sym_path(sym_t *s, const char *p) {
    if (s->np == s->capp) {
        s->capp = s->capp ? s->capp * 2 : 32;
        s->paths = (char **)xrealloc(s->paths, s->capp * sizeof(char *));
    }
    s->paths[s->np] = xstrdup(p);
    return (uint32_t)s->np++;
}

static void sym_push_row(sym_t *s, uint64_t addr, uint32_t file, uint32_t line, int end) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 4096;
        s->rows = (row_t *)xrealloc(s->rows, s->cap * sizeof(row_t));
    }
    s->rows[s->n].addr = addr;
    s->rows[s->n].file = file;
    s->rows[s->n].line = line;
    s->rows[s->n].end  = (uint8_t)(end ? 1 : 0);
    s->n++;
}

static char *join_path(const char *dir, const char *file) {
    if (!file || !file[0]) return xstrdup("<no-file>");
    /* 已经是绝对路径（盘符或 UNC / 正斜杠根）就直接用 */
    if ((file[0] && file[1] == ':') || file[0] == '/' || file[0] == '\\') return xstrdup(file);
    if (!dir || !dir[0]) return xstrdup(file);

    size_t dl = strlen(dir), fl = strlen(file);
    int need_sep = (dir[dl - 1] != '/' && dir[dl - 1] != '\\');
    char *r = (char *)xmalloc(dl + (need_sep ? 1 : 0) + fl + 1);
    memcpy(r, dir, dl);
    size_t o = dl;
    if (need_sep) r[o++] = '/';
    memcpy(r + o, file, fl);
    r[o + fl] = 0;
    return r;
}

typedef struct { char *name; uint64_t dir; } fent_t;

/* 解析一个 CU 的 line program（DWARF v2-v4）。v5 的格式不同，整段跳过。 */
static void parse_line_unit(sym_t *sym, const uint8_t **pp, const uint8_t *sec_end,
                            uint64_t image_base, uint32_t soi) {
    const uint8_t *p = *pp;
    if (p + 4 > sec_end) { *pp = sec_end; return; }

    uint32_t unit_len = rd_u32(&p);
    if (unit_len == 0xFFFFFFFFu) {          /* DWARF64，本工具不处理 */
        sym->skipped_units++;
        *pp = sec_end;
        return;
    }
    const uint8_t *unit_end = p + unit_len;
    if (unit_end > sec_end) unit_end = sec_end;

    uint16_t version = (uint16_t)(p[0] | (p[1] << 8));
    p += 2;

    if (version < 2 || version > 4) {
        sym->skipped_units++;
        *pp = unit_end;
        return;
    }

    uint32_t header_len = rd_u32(&p);
    const uint8_t *prog = p + header_len;
    if (prog > unit_end) { *pp = unit_end; return; }

    uint8_t min_inst    = *p++;
    uint8_t max_ops     = (version >= 4) ? *p++ : 1;   /* v2/v3 没有这个字段 */
    uint8_t is_stmt_def = *p++;
    int8_t  line_base   = (int8_t)*p++;
    uint8_t line_range  = *p++;
    uint8_t opcode_base = *p++;

    if (max_ops == 0) max_ops = 1;
    if (line_range == 0) line_range = 1;   /* 防除零；正常产物里不会为 0 */

    const uint8_t *std_lens = p;
    p += (opcode_base > 0) ? (size_t)(opcode_base - 1) : 0;

    /* ---- include_directories ---- */
    char  **dirs = NULL;
    size_t  nd = 0, capd = 0;
    while (p < unit_end && *p) {
        const char *s = (const char *)p;
        size_t l = strlen(s);
        if (nd == capd) { capd = capd ? capd * 2 : 8; dirs = (char **)xrealloc(dirs, capd * sizeof(char *)); }
        dirs[nd++] = xstrndup(s, l);
        p += l + 1;
    }
    if (p < unit_end) p++;   /* 跳过终止的空串 */

    /* ---- file_names（索引从 1 开始，files[0] 占位） ---- */
    fent_t *files = NULL;
    size_t  nf = 0, capf = 0;
    {
        capf = 8;
        files = (fent_t *)xmalloc(capf * sizeof(fent_t));
        files[nf].name = xstrdup("");   /* 占位 */
        files[nf].dir  = 0;
        nf++;
    }
    while (p < unit_end && *p) {
        const char *name = (const char *)p;
        size_t l = strlen(name);
        p += l + 1;
        uint64_t dir  = rd_uleb(&p);
        (void)rd_uleb(&p);   /* mtime */
        (void)rd_uleb(&p);   /* length */
        if (nf == capf) { capf *= 2; files = (fent_t *)xrealloc(files, capf * sizeof(fent_t)); }
        files[nf].name = xstrndup(name, l);
        files[nf].dir  = dir;
        nf++;
    }
    if (p < unit_end) p++;

    /* 每个 file 索引的完整路径只解析一次 */
    char **resolved = (char **)xmalloc(nf * sizeof(char *));
    for (size_t i = 0; i < nf; i++) resolved[i] = NULL;

    /* ---- 状态机 ---- */
    uint64_t address   = 0;
    uint64_t op_index  = 0;
    uint32_t file      = 1;
    int64_t  line      = 1;
    uint64_t column    = 0;
    int      is_stmt   = is_stmt_def;
    int      basic_block = 0, prologue_end = 0, epilogue_begin = 0;
    uint64_t isa = 0, discriminator = 0;

    int truncated = 0;

    #define EMIT(END_FLAG)                                                        \
        do {                                                                      \
            uint64_t rva = (image_base && address >= image_base &&                \
                            (address - image_base) < (uint64_t)(soi ? soi : 0x10000000)) \
                           ? (address - image_base) : address;                    \
            uint32_t fi = file;                                                   \
            if (fi >= nf) fi = 0;                                                 \
            if (!resolved[fi]) {                                                  \
                const char *fn = files[fi].name;                                  \
                const char *dn = "";                                              \
                /* DWARF 约定：dir_index 0 表示 CU 的 comp_dir，N>=1 才是           \
                   include_directories[N-1]。直接拿 dir 下标去索引会整体错位。      */ \
                if (files[fi].dir >= 1 && (files[fi].dir - 1) < nd)                \
                    dn = dirs[files[fi].dir - 1];                                  \
                resolved[fi] = join_path(dn, fn);                                 \
            }                                                                     \
            uint32_t path_idx = sym_path(sym, resolved[fi]);                       \
            sym_push_row(sym, rva, path_idx, (uint32_t)(line > 0 ? line : 0), (END_FLAG)); \
        } while (0)

    const uint8_t *q = prog;
    while (q < unit_end) {
        uint8_t op = *q++;

        if (op >= opcode_base && opcode_base != 0) {
            uint64_t adj = (uint64_t)(op - opcode_base);
            uint64_t adv = adj / line_range;
            line += (int64_t)line_base + (int64_t)(adj % line_range);
            address += (uint64_t)min_inst * ((op_index + adv) / max_ops);
            op_index = (op_index + adv) % max_ops;
            EMIT(0);
            discriminator = 0;
            basic_block = 0;
        } else if (op == 0) {
            if (q >= unit_end) { truncated = 1; break; }
            uint64_t elen = rd_uleb(&q);
            const uint8_t *nxt = q + elen;
            if (nxt > unit_end) { truncated = 1; break; }
            if (q >= nxt) { q = nxt; continue; }
            uint8_t sub = *q++;
            switch (sub) {
            case 1:  /* end_sequence */
                EMIT(1);
                address = 0; op_index = 0; file = 1; line = 1; column = 0;
                is_stmt = is_stmt_def; basic_block = prologue_end = epilogue_begin = 0;
                isa = 0; discriminator = 0;
                break;
            case 2: { /* set_address：地址是 8 字节（只处理 x64） */
                if ((size_t)(nxt - q) >= 8) {
                    uint64_t a = 0;
                    for (int i = 0; i < 8; i++) a |= (uint64_t)q[i] << (i * 8);
                    address = a;
                }
                op_index = 0;
                break;
            }
            case 3: { /* define_file：追加一个文件名 */
                const char *nm = (const char *)q;
                size_t l = strlen(nm);
                if ((const uint8_t *)nm + l < nxt) {
                    q += l + 1;
                    uint64_t d = rd_uleb(&q);
                    (void)rd_uleb(&q); (void)rd_uleb(&q);
                    if (nf == capf) { capf *= 2; files = (fent_t *)xrealloc(files, capf * sizeof(fent_t)); resolved = (char **)xrealloc(resolved, capf * sizeof(char *)); }
                    files[nf].name = xstrndup(nm, l);
                    files[nf].dir  = d;
                    resolved[nf]   = NULL;
                    nf++;
                }
                break;
            }
            case 4: discriminator = rd_uleb(&q); break;
            default: break;
            }
            q = nxt;
        } else {
            switch (op) {
            case 1: EMIT(0); discriminator = 0; basic_block = 0; break;   /* copy */
            case 2: address += rd_uleb(&q) * (uint64_t)min_inst; op_index = 0; break;
            case 3: line += rd_sleb(&q); break;
            case 4: file = (uint32_t)rd_uleb(&q); break;
            case 5: column = rd_uleb(&q); break;
            case 6: is_stmt = !is_stmt; break;
            case 7: basic_block = 1; break;
            case 8: address += (uint64_t)(((255 - (int)opcode_base) / (int)line_range) * (int)min_inst); op_index = 0; break;
            case 9: address += rd_uleb(&q); op_index = 0; break;
            case 10: prologue_end = 1; break;
            case 11: epilogue_begin = 1; break;
            case 12: isa = rd_uleb(&q); break;
            default: {
                /* 未知标准 opcode：按 header 里的操作数个数表跳过 */
                int idx = (int)op - 1;
                int cnt = (idx >= 0 && idx < (int)opcode_base - 1) ? std_lens[idx] : 0;
                for (int i = 0; i < cnt; i++) (void)rd_uleb(&q);
                break;
            }
            }
        }
    }
    #undef EMIT

    (void)truncated;   /* 截断的尾段直接丢弃，不影响已收的行 */
    /* 这几个状态寄存器本工具不输出，但 DWARF 状态机要求按规范维护它们，
       漏掉会让后续 opcode 的偏移错位 */
    (void)column; (void)basic_block; (void)prologue_end; (void)epilogue_begin;
    (void)isa; (void)discriminator; (void)is_stmt;

    for (size_t i = 0; i < nd; i++) free(dirs[i]);
    free(dirs);
    for (size_t i = 0; i < nf; i++) { free(files[i].name); if (resolved[i]) free(resolved[i]); }
    free(files);
    free(resolved);

    sym->units++;
    *pp = unit_end;
}

static int cmp_row(const void *a, const void *b) {
    const row_t *x = (const row_t *)a, *y = (const row_t *)b;
    if (x->addr < y->addr) return -1;
    if (x->addr > y->addr) return 1;
    return 0;
}

static void sym_build(sym_t *sym, pe_t *pe) {
    size_t sz = 0;
    uint8_t *sec = pe_section(pe, ".debug_line", &sz);
    if (!sec) {
        fprintf(stderr, "sym_addr: 产物里没有 .debug_line —— 说明构建时没开 -gdwarf-4\n");
        fprintf(stderr, "          裸 -g 在 Windows 下产 CodeView，必须显式 -gdwarf-4（见 docs/13）\n");
        exit(3);
    }

    const uint8_t *p   = sec;
    const uint8_t *end = sec + sz;
    while (p < end) {
        const uint8_t *before = p;
        parse_line_unit(sym, &p, end, pe->image_base, pe->size_of_image);
        if (p <= before) break;   /* 防死循环 */
    }

    qsort(sym->rows, sym->n, sizeof(row_t), cmp_row);
}

/* 查表：找最后一个 addr <= rva 的行；若那行是 sequence 结束标记则视为未命中 */
static int sym_lookup(sym_t *sym, uint64_t rva, const char **path, uint32_t *line) {
    size_t lo = 0, hi = sym->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (sym->rows[mid].addr <= rva) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return 0;
    const row_t *r = &sym->rows[lo - 1];
    if (r->end) return 0;
    *path = sym->paths[r->file];
    *line = r->line;
    return 1;
}

/* ============================ COFF 符号表（nearest symbol） ============================ */
/* DWARF 只覆盖带 -gdwarf-4 编出来的源文件；mingw 的 crt2.o / libmingw32 之类
 * 是预编译进来的，没有行表。PDB 在这种地方给的是 "nearest symbol"，
 * 我们从 PE 自带的 COFF 符号表里算出同样的东西。 */

typedef struct { uint64_t rva; char *name; } sym_ent;

static sym_ent *g_syms;
static size_t   g_nsyms;

static int cmp_sym(const void *a, const void *b) {
    const sym_ent *x = (const sym_ent *)a, *y = (const sym_ent *)b;
    if (x->rva < y->rva) return -1;
    if (x->rva > y->rva) return 1;
    return 0;
}

static void load_coff_syms(pe_t *pe) {
    DWORD pst = pe->nt->FileHeader.PointerToSymbolTable;
    DWORD n   = pe->nt->FileHeader.NumberOfSymbols;
    if (!pst || !n) return;
    if ((size_t)pst + (size_t)n * 18 > pe->size) return;

    size_t st = (size_t)pst + (size_t)n * 18;   /* string table 紧跟符号表 */

    g_syms = (sym_ent *)xmalloc((size_t)n * sizeof(sym_ent));

    for (DWORD i = 0; i < n; i++) {
        const uint8_t *s = pe->data + pst + (size_t)i * 18;
        char namebuf[16];
        const char *nm = NULL;

        if (s[0] == 0 && s[1] == 0 && s[2] == 0 && s[3] == 0) {
            uint32_t off = (uint32_t)s[4] | ((uint32_t)s[5] << 8) | ((uint32_t)s[6] << 16) | ((uint32_t)s[7] << 24);
            if (st + off < pe->size) nm = (const char *)(pe->data + st + off);
        } else {
            memcpy(namebuf, s, 8);
            namebuf[8] = 0;
            nm = namebuf;
        }

        int16_t  secnum  = (int16_t)(s[12] | (s[13] << 8));
        uint8_t  storage = s[16];
        uint8_t  naux    = s[17];

        if (nm && nm[0] && secnum > 0 && secnum <= pe->nsec &&
            (storage == 2 /* EXTERNAL */ || storage == 3 /* STATIC */)) {
            uint32_t val = (uint32_t)s[8] | ((uint32_t)s[9] << 8) |
                           ((uint32_t)s[10] << 16) | ((uint32_t)s[11] << 24);
            g_syms[g_nsyms].rva  = (uint64_t)pe->sec[secnum - 1].VirtualAddress + val;
            g_syms[g_nsyms].name = xstrdup(nm);
            g_nsyms++;
        }
        i += naux;   /* 跳过本条符号的辅助记录 */
    }

    qsort(g_syms, g_nsyms, sizeof(sym_ent), cmp_sym);
}

/* 找 rva 之前最近的一个符号 */
static const sym_ent *sym_nearest(uint64_t rva) {
    size_t lo = 0, hi = g_nsyms;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g_syms[mid].rva <= rva) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return NULL;
    return &g_syms[lo - 1];
}

/* ============================ 命令行 ============================ */

typedef struct { uint64_t *v; size_t n, cap; } u64vec;

static void vec_push(u64vec *vec, uint64_t x) {
    if (vec->n == vec->cap) { vec->cap = vec->cap ? vec->cap * 2 : 16; vec->v = (uint64_t *)xrealloc(vec->v, vec->cap * sizeof(uint64_t)); }
    vec->v[vec->n++] = x;
}

/* 从 crash.json 里扫出所有 "rva": <数字>（address_rva 不会被误命中，因为键名不同） */
static void scan_crash_json(const char *path, u64vec *out) {
    FILE *f = fopen(path, "rb");
    if (!f) die("打不开 crash.json");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *buf = (char *)xmalloc((size_t)n + 1);
    size_t got = fread(buf, 1, (size_t)n, f);
    buf[got] = 0;
    fclose(f);

    const char *key = "\"rva\"";
    const char *p = buf;
    while ((p = strstr(p, key)) != NULL) {
        p += strlen(key);
        while (*p == ' ' || *p == '\t' || *p == ':') p++;
        if (*p >= '0' && *p <= '9') vec_push(out, strtoull(p, NULL, 10));
    }
    free(buf);
}

int main(int argc, char **argv) {
    const char *exe_path = NULL;
    const char *crash_json = NULL;
    int stats_only = 0;
    int has_near = 0;
    uint64_t near_rva = 0;
    u64vec rvas = {0};

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-exe") == 0 && i + 1 < argc)            exe_path = argv[++i];
        else if (strcmp(argv[i], "-crash") == 0 && i + 1 < argc)      crash_json = argv[++i];
        else if (strcmp(argv[i], "-stats") == 0)                      stats_only = 1;
        else if (strcmp(argv[i], "-near") == 0 && i + 1 < argc)     { near_rva = strtoull(argv[++i], NULL, 0); has_near = 1; }
        else if (strcmp(argv[i], "-rva") == 0) { /* 后续全是数字 */ }
        else if (argv[i][0] >= '0' && argv[i][0] <= '9')              vec_push(&rvas, strtoull(argv[i], NULL, 0));
        else if (strncmp(argv[i], "0x", 2) == 0 || strncmp(argv[i], "0X", 2) == 0)
                                                                      vec_push(&rvas, strtoull(argv[i], NULL, 0));
    }

    if (!exe_path) {
        fprintf(stderr,
            "用法:\n"
            "  sym_addr.exe -exe <产物.exe> -rva <n> [<n> ...]\n"
            "  sym_addr.exe -exe <产物.exe> -crash <crash.json>\n"
            "  sym_addr.exe -exe <产物.exe> -stats\n");
        return 2;
    }

    if (crash_json) scan_crash_json(crash_json, &rvas);

    pe_t pe;
    pe_load(&pe, exe_path);

    sym_t sym;
    sym_init(&sym);
    sym_build(&sym, &pe);
    load_coff_syms(&pe);

    printf("exe        : %s\n", exe_path);
    printf("image_base : 0x%llX\n", (unsigned long long)pe.image_base);
    printf("size_image : %u\n", pe.size_of_image);
    printf("units      : %d (skipped %d)\n", sym.units, sym.skipped_units);
    printf("rows       : %llu\n", (unsigned long long)sym.n);
    printf("paths      : %llu\n", (unsigned long long)sym.np);
    printf("coff_syms  : %llu%s\n", (unsigned long long)g_nsyms,
           g_nsyms ? "" : "  (lld 未写 COFF 符号表 —— CRT 帧只能给地址，拿不到函数名)");

    if (has_near) {
        printf("\n=== rva %llu 附近的表项（窗口 +-256）===\n", (unsigned long long)near_rva);
        for (size_t i = 0; i < sym.n; i++) {
            uint64_t a = sym.rows[i].addr;
            if (a + 256 >= near_rva && a <= near_rva + 256)
                printf("  rva=%-10llu line=%-6u end=%d %s\n",
                       (unsigned long long)a, sym.rows[i].line, sym.rows[i].end,
                       sym.paths[sym.rows[i].file]);
        }
    }

    if (stats_only) return 0;

    printf("\n%-12s %-8s %s\n", "rva", "line", "file");
    printf("------------ -------- ----------------------------------------\n");

    for (size_t i = 0; i < rvas.n; i++) {
        const char *path = NULL;
        uint32_t line = 0;
        int hit = sym_lookup(&sym, rvas.v[i], &path, &line);

        /* 即使没有行号，也给出最近的函数名 —— 等价 PDB 的 nearest symbol */
        char nearbuf[192];
        nearbuf[0] = 0;
        const sym_ent *ne = sym_nearest(rvas.v[i]);
        if (ne) {
            unsigned long long off = (unsigned long long)(rvas.v[i] - ne->rva);
            snprintf(nearbuf, sizeof(nearbuf), "  [%s+0x%llX]", ne->name, off);
        }

        if (hit)
            printf("%-12llu %-8u %s%s\n", (unsigned long long)rvas.v[i], line, path, nearbuf);
        else
            printf("%-12llu %-8s <无行号>%s\n", (unsigned long long)rvas.v[i], "-", nearbuf);
    }
    return 0;
}
