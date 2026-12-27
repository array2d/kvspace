#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define VALUE_REGION_SIZE (8UL * 64 * 64 * 64 * 64)
static int failures;
#define CHECK(cond,...) \
    do { \
        if (!(cond)) { \
            failures++; \
            fprintf(stderr, "  FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__); \
            fprintf(stderr, "\n"); \
        } \
    } while (0)
int main(void) {
    char dir[] = "/tmp/kvspace-storage-abi-XXXXXX";
    if (!mkdtemp(dir))
        return 2;
    char db[256];
    snprintf(db, sizeof db, "shm://%s/db", dir);
    void *h = kvspaceConnect(db);
    CHECK(h != NULL, "connect");
    if (!h)
        return 2;
    uint64_t off = 0;
    CHECK(kvspaceRealloc(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL, 8, 5, &off) == KVSPACE_OK,"realloc create");
    CHECK(off % 8 == 0, "record must be aligned");
    uint64_t created = off;
    uint64_t got = 0;
    CHECK(kvspaceResolveOffset(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL, &got) ==
              KVSPACE_OK,"resolve created");
    CHECK(got == created, "resolve 偏移 %llu != realloc %llu",
          (unsigned long long)got, (unsigned long long)created);
    CHECK(kvspaceResolveOffset(h, "/nope", 5, NULL, KVSPACE_TEXT_LITERAL, &got) == KVSPACE_MISSING,
          "resolve missing key");
    CHECK(kvspaceRealloc(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL, 4, 5, &off) == KVSPACE_OK,"realloc shrink");
    CHECK(off == created, "容量内原地必须返回同一偏移（%llu != %llu）",
          (unsigned long long)off, (unsigned long long)created);
    CHECK(kvspaceRealloc(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL, 4, 5, &off) == KVSPACE_OK &&
              off == created,
          "realloc 同尺寸仍应原地");
    CHECK(kvspaceRealloc(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL, 65536, 5, &off) == KVSPACE_OK,"realloc grow");
    CHECK(off != created, "超容量必须搬移（偏移没变：%llu）",
          (unsigned long long)off);
    uint64_t moved = off;
    CHECK(kvspaceResolveOffset(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL, &got) ==
              KVSPACE_OK && got == moved,
          "resolve 应指向新偏移");
    CHECK(kvspaceRealloc(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL, 8, 5, &off) == KVSPACE_OK &&
              off == moved,
          "搬移后缩小应在新盒子内原地");
    CHECK(kvspaceFree(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "free value");
    CHECK(kvspaceResolveOffset(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL, &got) ==
              KVSPACE_MISSING,
          "free 后应 MISSING");
    CHECK(kvspaceFree(h, "/v", 2, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_MISSING,
          "重复 free 应 MISSING");
    CHECK(kvspaceMakeIndex(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,"makeindex /d/");
    uint64_t d_off = 0;
    CHECK(kvspaceResolveOffset(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, &d_off) == KVSPACE_OK,
          "resolve /d/");
    CHECK(kvspaceMakeIndex(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
          "makeindex 幂等");
    CHECK(kvspaceResolveOffset(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, &got) ==
              KVSPACE_OK && got == d_off,
          "幂等 makeindex 不得搬移索引自身");
    CHECK(kvspaceMakeIndex(h, "/notindex", 9, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
          "makeindex 非索引 key 应 INVALID");
    {
        uint8_t *base = kvspaceXvalueInProcessAddress(h);
        CHECK(base != NULL, "shm 必须有值区基址");
        uint64_t voff = 0;
        CHECK(kvspaceRealloc(h, "/base/probe", 11, NULL, KVSPACE_TEXT_LITERAL, 8, 0, &voff) ==
                  KVSPACE_OK,"realloc probe");
        uint64_t roff = 0;
        CHECK(kvspaceResolveOffset(h, "/base/probe", 11, NULL, KVSPACE_TEXT_LITERAL, &roff) ==
                  KVSPACE_OK,"resolve probe");
        CHECK(roff == voff, "resolve 偏移应与 realloc 一致");
        const uint8_t *wire = base + roff;
        uint64_t bodylen = 0;
        for (int i = 0; i < 8; i++)
            bodylen |= (uint64_t)wire[i] << (8 * i);
        CHECK(bodylen == 8, "head bodylen 应为 8（实际 %llu）",
              (unsigned long long)bodylen);
        CHECK(wire[8] == 0 && wire[9] == 0, "attrslen 应为 0");
        CHECK(wire[10] == KVSPACE_STORAGE_INLINE, "新值必须直接存放数据");
        for (int index = 11; index < 16; ++index)
            CHECK(wire[index] == 0, "padding 必须全零");
        CHECK(wire[16] == 0 && wire[23] == 0, "新建 body 必须清零");
        uint64_t big_offset = 0;
        CHECK(kvspaceRealloc(h, "/base/grow", 10, NULL, KVSPACE_TEXT_LITERAL, 1u << 20, 0, &big_offset) == KVSPACE_OK,"realloc 大块触发扩容");
        CHECK(kvspaceXvalueInProcessAddress(h) == base, "扩容后基址必须不变");
    }
    int64_t n = -1;
    uint64_t m = 0;
    CHECK(kvspaceRealloc(h, "/notindex", 9, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &off) ==
              KVSPACE_OK,
          "seed /notindex");
    CHECK(kvspaceListLength(h, "/notindex", 9, NULL, KVSPACE_TEXT_LITERAL, &n, &m) ==
              KVSPACE_NOT_INDEX,
          "listlen 存在的非索引应 NOT_INDEX");
    CHECK(kvspaceListLength(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, &n, &m) == KVSPACE_OK,
          "listlen 空索引");
    CHECK(n == 0 && m == 0, "空索引应 N=M=0（实际 N=%lld M=%u）",
          (long long)n, (unsigned)m);
    CHECK(kvspaceRealloc(h, "/d/aa", 5, NULL, KVSPACE_TEXT_LITERAL, 2, 0, &off) == KVSPACE_OK,
          "realloc /d/aa");
    CHECK(kvspaceRealloc(h, "/d/bbbbbb", 9, NULL, KVSPACE_TEXT_LITERAL, 2, 0, &off) ==
              KVSPACE_OK,
          "realloc /d/bbbbbb");
    CHECK(kvspaceMakeIndex(h, "/d/c/", 5, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
          "makeindex /d/c/");
    CHECK(kvspaceListLength(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, &n, &m) == KVSPACE_OK,
          "listlen 三子项");
    CHECK(n == 3, "N 应为 3（实际 %lld）", (long long)n);
    CHECK(m == 6, "M 应为 6（实际 %u）", (unsigned)m);
    uint64_t len = 0, cnt = 0;
    uint64_t gen = 0;
    CHECK(kvspaceList(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &len, &cnt, &gen) ==
              KVSPACE_OK,"list NULL 探测");
    CHECK(len == 13, "探测长度应为 13（实际 %u）", (unsigned)len);
    CHECK(cnt == 3, "探测个数应为 3（实际 %u）", (unsigned)cnt);
    CHECK(gen != 0, "generation 应前进（实际 0）");
    uint64_t gen_before = gen;
    char small[8];
    len = 0;
    cnt = 0;
    gen = 0;
    CHECK(kvspaceList(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, small, sizeof small, &len, &cnt, &gen) == KVSPACE_CAPACITY,
          "容量不足应 CAPACITY");
    CHECK(len == 13 && cnt == 3, "容量不足仍须写出所需值（len=%u cnt=%u）",
          (unsigned)len, (unsigned)cnt);
    char buf[64];
    len = 0;
    cnt = 0;
    memset(buf, 0x7f, sizeof buf);
    CHECK(kvspaceList(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, buf, sizeof buf, &len, &cnt, &gen) == KVSPACE_OK,"list 正常");
    CHECK(len == 13 && cnt == 3, "正常路径 len/cnt");
    {
        int seen_aa = 0, seen_bb = 0, seen_c = 0;
        uint64_t p = 0;
        while (p < len) {
            const char *name = buf + p;
            size_t l = strlen(name);
            if (strcmp(name, "aa") == 0)
                seen_aa = 1;
            else if (strcmp(name, "bbbbbb") == 0)
                seen_bb = 1;
            else if (strcmp(name, "c/") == 0)
                seen_c = 1;
            p += (uint64_t)l + 1;
        }
        CHECK(seen_aa && seen_bb && seen_c,
              "list 缺少子项（aa=%d bb=%d c/= %d）", seen_aa, seen_bb, seen_c);
    }
    CHECK(kvspaceRealloc(h, "/d/aa", 5, NULL, KVSPACE_TEXT_LITERAL, 2, 0, &off) == KVSPACE_OK,
          "realloc 覆盖已有值");
    gen = 0;
    CHECK(kvspaceList(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &len, &cnt, &gen) ==
              KVSPACE_OK,
          "list 取值后 generation");
    CHECK(gen == gen_before,
          "纯值修改不得前进 generation（%llu -> %llu）",
          (unsigned long long)gen_before, (unsigned long long)gen);
    CHECK(kvspaceRealloc(h, "/d/cc", 5, NULL, KVSPACE_TEXT_LITERAL, 2, 0, &off) == KVSPACE_OK,
          "realloc 新增 key");
    gen = 0;
    CHECK(kvspaceList(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &len, &cnt, &gen) ==
              KVSPACE_OK,
          "list 新增后 generation");
    CHECK(gen != gen_before, "新增 key 必须前进 generation");
    uint64_t gen_after_add = gen;
    CHECK(kvspaceFree(h, "/d/cc", 5, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
          "free /d/cc");
    gen = 0;
    CHECK(kvspaceList(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &len, &cnt, &gen) ==
              KVSPACE_OK,
          "list 删除后 generation");
    CHECK(gen != gen_after_add, "删除 key 必须前进 generation");
    CHECK(kvspaceFree(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_HAS_CHILDREN, "非空索引应 HAS_CHILDREN");
    CHECK(kvspaceFree(h, "/d/aa", 5, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "free aa");
    CHECK(kvspaceFree(h, "/d/bbbbbb", 9, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "free bb");
    CHECK(kvspaceFree(h, "/d/c/", 5, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "free c/");
    CHECK(kvspaceFree(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,"空索引应可删（实际：）");
    CHECK(kvspaceResolveOffset(h, "/d/", 3, NULL, KVSPACE_TEXT_LITERAL, &got) ==
              KVSPACE_MISSING,
          "空索引删后应 MISSING");
    {
        uint64_t x = 0;
        CHECK(kvspaceMakeIndex(h, "/dt/", 4, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "deltree seed /dt/");
        CHECK(kvspaceMakeIndex(h, "/dt/src/", 8, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "deltree seed /dt/src/");
        CHECK(kvspaceRealloc(h, "/dt/src", 7, NULL, KVSPACE_TEXT_LITERAL, 2, 0, &x) ==
                  KVSPACE_OK,
              "deltree seed /dt/src value form");
        uint64_t sibling = x;
        CHECK(kvspaceRealloc(h, "/dt/src/a", 9, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &x) ==
                  KVSPACE_OK,
              "deltree seed /dt/src/a");
        CHECK(kvspaceMakeIndex(h, "/dt/src/sub/", 12, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "deltree seed /dt/src/sub/");
        CHECK(kvspaceRealloc(h, "/dt/src/sub/y", 13, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &x) ==
                  KVSPACE_OK,
              "deltree seed /dt/src/sub/y");
        CHECK(kvspaceRealloc(h, "/dt/keep", 8, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &x) ==
                  KVSPACE_OK,
              "deltree seed /dt/keep");
        CHECK(kvspaceRealloc(h, "/dt/keepx/a", 11, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &x) ==
                  KVSPACE_OK,
              "deltree seed /dt/keepx/a");
        CHECK(kvspaceDeleteTree(h, "/dt/src", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "deltree 必须以 / 结尾");
        CHECK(kvspaceResolveOffset(h, "/dt/src/sub/y", 13, NULL, KVSPACE_TEXT_LITERAL, &x) == KVSPACE_OK,
              "非法删除不能影响后代");
        CHECK(kvspaceDeleteTree(h, "/dt/src/", 8, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,"deltree");
        CHECK(kvspaceResolveOffset(h, "/dt/src", 7, NULL, KVSPACE_TEXT_LITERAL, &x) == KVSPACE_OK && x == sibling,
              "deltree 必须保留同名普通键及其偏移");
        CHECK(kvspaceResolveOffset(h, "/dt/src/", 8, NULL, KVSPACE_TEXT_LITERAL, &x) ==
                  KVSPACE_MISSING,
              "deltree 后根（目录形态）应 MISSING");
        CHECK(kvspaceResolveOffset(h, "/dt/src/a", 9, NULL, KVSPACE_TEXT_LITERAL, &x) ==
                  KVSPACE_MISSING,
              "deltree 后后代 a 应 MISSING");
        CHECK(kvspaceResolveOffset(h, "/dt/src/sub/y", 13, NULL, KVSPACE_TEXT_LITERAL, &x) ==
                  KVSPACE_MISSING,
              "deltree 后后代 sub/y 应 MISSING");
        CHECK(kvspaceResolveOffset(h, "/dt/keep", 8, NULL, KVSPACE_TEXT_LITERAL, &x) == KVSPACE_OK,
              "deltree 不得误删兄弟 /dt/keep");
        CHECK(kvspaceResolveOffset(h, "/dt/keepx/a", 11, NULL, KVSPACE_TEXT_LITERAL, &x) ==
                  KVSPACE_OK,
              "deltree 不得误删 /dt/keepx/a");
        CHECK(kvspaceDeleteTree(h, "/dt/src/", 8, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "deltree 应幂等");
        CHECK(kvspaceResolveOffset(h, "/dt/src", 7, NULL, KVSPACE_TEXT_LITERAL, &x) == KVSPACE_OK && x == sibling,
              "索引不存在时不得删除普通键");
        CHECK(kvspaceDeleteTree(h, "/dt/nope/", 9, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "deltree 不存在的 key 应幂等成功");
        CHECK(kvspaceResolveOffset(h, "/dt/keep", 8, NULL, KVSPACE_TEXT_LITERAL, &x) == KVSPACE_OK,
              "幂等 deltree 不得波及兄弟");
    }
    {
        uint64_t x = 0;
        CHECK(kvspaceMakeIndex(h, "/gone/", 6, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "seed /gone/");
        CHECK(kvspaceFree(h, "/gone/", 6, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "free /gone/");
        int64_t gc = -1;
        uint64_t gm = 99;
        CHECK(kvspaceListLength(h, "/gone/", 6, NULL, KVSPACE_TEXT_LITERAL, &gc, &gm) ==
                  KVSPACE_MISSING,
              "不存在的索引 listlen 必须 MISSING（实际 n=%lld）", (long long)gc);
        uint64_t glen = 77, gcnt = 77;
        uint64_t ggen = 0;
        CHECK(kvspaceList(h, "/gone/", 6, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &glen, &gcnt, &ggen) == KVSPACE_MISSING,
              "不存在的索引 list 必须 MISSING");
        CHECK(kvspaceMakeIndex(h, "/empty/", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "seed /empty/");
        CHECK(kvspaceListLength(h, "/empty/", 7, NULL, KVSPACE_TEXT_LITERAL, &gc, &gm) ==
                  KVSPACE_OK && gc == 0 && gm == 0,
              "存在的空索引必须 OK/0/0（实际的 n=%lld m=%u）",
              (long long)gc, (unsigned)gm);
        CHECK(kvspaceList(h, "/empty/", 7, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &glen, &gcnt, &ggen) == KVSPACE_OK && glen == 0 && gcnt == 0,
              "存在的空索引 list 必须 OK/0/0");
    }
    {
        uint64_t x = 0;
        int64_t tc = -1;
        uint64_t tm = 99;
        uint64_t tl = 99, tn = 99;
        uint64_t tg = 0;
        CHECK(kvspaceListLength(h, "/never", 6, NULL, KVSPACE_TEXT_LITERAL, &tc, &tm) ==
                  KVSPACE_MISSING,
              "不存在的普通 key 应 MISSING（不是 NOT_INDEX）");
        CHECK(kvspaceListLength(h, "/never/", 7, NULL, KVSPACE_TEXT_LITERAL, &tc, &tm) ==
                  KVSPACE_MISSING,
              "不存在的索引形态 key 应 MISSING");
        CHECK(kvspaceList(h, "/never", 6, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &tl, &tn, &tg) == KVSPACE_MISSING,
              "list 不存在的普通 key 应 MISSING");
        CHECK(kvspaceRealloc(h, "/plain", 6, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &x) ==
                  KVSPACE_OK,
              "seed /plain");
        CHECK(kvspaceListLength(h, "/plain", 6, NULL, KVSPACE_TEXT_LITERAL, &tc, &tm) ==
                  KVSPACE_NOT_INDEX,
              "存在的非索引 key 应 NOT_INDEX");
        CHECK(kvspaceList(h, "/plain", 6, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &tl, &tn, &tg) == KVSPACE_NOT_INDEX,
              "list 存在的非索引 key 应 NOT_INDEX");
        CHECK(kvspaceListLength(h, "/empty/", 7, NULL, KVSPACE_TEXT_LITERAL, &tc, &tm) ==
                  KVSPACE_OK && tc == 0 && tm == 0,
              "同批对照：存在的空索引仍应 OK/0/0");
    }
    {
        uint64_t y = 0;
        int64_t oc = -1;
        uint64_t om = 0;
        CHECK(kvspaceMakeIndex(h, "/only/child/", 12, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "seed /only/child/");
        CHECK(kvspaceListLength(h, "/only/", 6, NULL, KVSPACE_TEXT_LITERAL, &oc, &om) ==
                  KVSPACE_OK && oc == 1,
              "只有后代的索引 listlen 必须 OK n=1（实际 rc/n 见上）");
        CHECK(om == 6, "最长子项名应是 \"child/\"（6 字节），实际 %u",
              (unsigned)om);
        CHECK(kvspaceResolveOffset(h, "/only/", 6, NULL, KVSPACE_TEXT_LITERAL, &y) ==
                  KVSPACE_MISSING,
              "无根值的索引 resolve 应 MISSING（问值，不问子项）");
        CHECK(kvspaceListLength(h, "/only", 5, NULL, KVSPACE_TEXT_LITERAL, &oc, &om) ==
                  KVSPACE_MISSING,
              "不存在的值形态 /only 应 MISSING");
        CHECK(kvspaceRealloc(h, "/only/", 6, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &y) ==
                  KVSPACE_OK,
              "给 /only/ 补根值");
        CHECK(kvspaceListLength(h, "/only", 5, NULL, KVSPACE_TEXT_LITERAL, &oc, &om) ==
                  KVSPACE_MISSING,
              "目录不会创建普通键 /only");
        CHECK(kvspaceMakeIndex(h, "/", 1, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "seed /");
        kvspace_anchor_t root_anchor = {0};
        CHECK(kvspaceAnchorOf(h, "/", 1, NULL, KVSPACE_TEXT_LITERAL, &root_anchor) == KVSPACE_OK,
              "anchor_of /");
        CHECK(kvspaceResolveOffset(h, ".kvspace-meta", 13, &root_anchor, KVSPACE_TEXT_LITERAL, &y) ==
                  KVSPACE_INVALID,
              "根 anchor 查保留路径 .kvspace-meta 应 INVALID");
        CHECK(kvspaceResolveOffset(h, ".kvspace-meta/x", 15, &root_anchor, KVSPACE_TEXT_LITERAL, &y) ==
                  KVSPACE_INVALID,
              "根 anchor 查保留子树 .kvspace-meta/x 应 INVALID");
    }
    kvspace_anchor_t dead_anchor = {
        .node_offset = UINT64_C(1) << 40,
        .depth = 0,
        .flags = KVSPACE_ANCHOR_FLAG_INDEX,
    };
    CHECK(kvspaceResolveOffset(h, "x", 1, &dead_anchor, KVSPACE_TEXT_LITERAL, &got) ==
              KVSPACE_ANCHOR_INVALID,
          "越界 key 区偏移应 ANCHOR_INVALID");
    kvspace_anchor_t misaligned = {
        .node_offset = 1,
        .depth = 0,
        .flags = KVSPACE_ANCHOR_FLAG_INDEX,
    };
    CHECK(kvspaceResolveOffset(h, "x", 1, &misaligned, KVSPACE_TEXT_LITERAL, &got) ==
              KVSPACE_ANCHOR_INVALID,
          "错位偏移应 ANCHOR_INVALID");
    uint64_t invalid_offset = 0;
    CHECK(kvspaceRealloc(h, "abc", 3, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &invalid_offset) ==
              KVSPACE_INVALID,
          "无前导 / 的 key 应 INVALID");
    CHECK(kvspaceRealloc(h, "/a//b", 5, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &invalid_offset) == KVSPACE_INVALID,
          "// 应 INVALID");
    CHECK(kvspaceMakeIndex(h, "/a//b/", 6, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID, "empty path segment");
    CHECK(kvspaceMakeIndex(h, "/.kvspace-meta-extra/", 21, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "distinct root name");
    CHECK(kvspaceMakeIndex(h, "/.kvspace-meta/x/", 17, NULL, KVSPACE_TEXT_LITERAL) ==
              KVSPACE_INVALID,
          "保留前缀的 / 子树应 INVALID");
    kvspaceClose(h);
    char cmd[320];
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "cleanup failed\n");
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("ok: storage abi\n");
    return 0;
}
