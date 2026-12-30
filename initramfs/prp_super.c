// Find a logical partition inside Android's "super" partition.
//
//   prp-super <super device> <name>     prints "<offset> <size>" in bytes
//
// Only reads. The layout is Android's liblp metadata format, version 10. PRP has no
// device-mapper tools, so this only handles partitions stored in one piece, which a
// loop device with an offset can open. Tries both copies of the metadata.

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define GEOMETRY_MAGIC 0x616c4467u
#define HEADER_MAGIC 0x414c5030u
#define RESERVED 4096
#define GEOMETRY 4096
#define SECTOR 512ull
#define MAX_METADATA (1024 * 1024)

typedef struct { uint32_t offset, count, entry; } table_t;

static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }

static table_t table(const uint8_t *header, int index) {
    const uint8_t *p = header + 80 + 12 * index;
    return (table_t){u32(p), u32(p + 4), u32(p + 8)};
}

// Whether the whole table lies inside the tables area.
static int fits(table_t t, uint32_t area, uint32_t min_entry) {
    return t.entry >= min_entry && t.offset <= area &&
           (uint64_t)t.count * t.entry <= area - t.offset;
}

static int search(const uint8_t *meta, uint32_t len, const char *want) {
    if(len < 128 || u32(meta) != HEADER_MAGIC) return -1;
    const uint32_t header_size = u32(meta + 8), area = u32(meta + 44);
    if(header_size < 128 || header_size > len || area > len - header_size) return -1;
    const uint8_t *tables = meta + header_size;
    const table_t parts = table(meta, 0), extents = table(meta, 1);
    if(!fits(parts, area, 52) || !fits(extents, area, 24)) return -1;

    for(uint32_t i = 0; i < parts.count; i++) {
        const uint8_t *p = tables + parts.offset + i * parts.entry;
        char name[37] = {0};
        memcpy(name, p, 36);
        if(strcmp(name, want) != 0) continue;
        const uint32_t first = u32(p + 40), count = u32(p + 44);
        if(count != 1 || first >= extents.count) {
            fprintf(stderr, "prp-super: %s is stored in %u pieces\n", want, count);
            return 1;
        }
        const uint8_t *e = tables + extents.offset + first * extents.entry;
        if(u32(e + 8) != 0 || u32(e + 20) != 0) {  // not linear, or on another device
            fprintf(stderr, "prp-super: %s has an unsupported layout\n", want);
            return 1;
        }
        printf("%llu %llu\n", (unsigned long long)(u64(e + 12) * SECTOR),
               (unsigned long long)(u64(e) * SECTOR));
        return 0;
    }
    fprintf(stderr, "prp-super: no partition named %s\n", want);
    return 1;
}

int main(int argc, char **argv) {
    if(argc != 3) {
        fprintf(stderr, "usage: %s <super device> <name>\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if(!f) { perror(argv[1]); return 1; }

    uint8_t geo[52];
    uint32_t max = 0, slots = 0;
    for(int copy = 0; copy < 2 && !max; copy++) {
        if(fseek(f, RESERVED + copy * GEOMETRY, SEEK_SET) != 0) break;
        if(fread(geo, 1, sizeof(geo), f) != sizeof(geo) || u32(geo) != GEOMETRY_MAGIC) continue;
        max = u32(geo + 40);
        slots = u32(geo + 44);
    }
    if(!max || max > MAX_METADATA || !slots || slots > 4) {
        fprintf(stderr, "prp-super: no Android partition table in %s\n", argv[1]);
        return 1;
    }
    uint8_t *meta = malloc(max);
    if(!meta) return 1;
    for(uint32_t copy = 0; copy < 2; copy++) {
        const long at = RESERVED + 2 * GEOMETRY + (long)(copy * slots * max);
        if(fseek(f, at, SEEK_SET) != 0 || fread(meta, 1, max, f) != max) continue;
        const int r = search(meta, max, argv[2]);
        if(r >= 0) return r;
    }
    fprintf(stderr, "prp-super: the partition table is damaged\n");
    return 1;
}
