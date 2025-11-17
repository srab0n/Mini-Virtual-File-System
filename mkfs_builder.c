
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>

#define BS 4096u               // block size
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12
#define DIR_ENTRY_SIZE 64

// Modes (octal per spec)
#define MODE_FILE  0100000u
#define MODE_DIR   0040000u


// dirent types
#define DTYPE_FILE 1u
#define DTYPE_DIR  2u

// ================= Layout helpers =================
static inline uint64_t div_round_up_u64(uint64_t a, uint64_t b){ return (a + b - 1) / b; }


// ================= CRC32 =================
uint32_t CRC32_TAB[256];
static void crc32_init(void){
    for (uint32_t i=0;i<256;i++){
        uint32_t c=i;
        for(int j=0;j<8;j++) c = (c&1)?(0xEDB88320u^(c>>1)):(c>>1);
        CRC32_TAB[i]=c;
    }
}
static uint32_t crc32(const void* data, size_t n){
    const uint8_t* p=(const uint8_t*)data; uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;i++) c = CRC32_TAB[(c^p[i])&0xFF] ^ (c>>8);
    return c ^ 0xFFFFFFFFu;
}

#pragma pack(push, 1)
typedef struct {
    // ===== superblock fields (must total 116 bytes; checksum last) =====
    uint32_t magic;               // 0x4D565346  ('MVSF')
    uint32_t version;             // 1
    uint32_t block_size;          // 4096
    uint64_t total_blocks;        // total blocks in image
    uint64_t inode_count;         // number of inodes
    uint64_t inode_bitmap_start;  // absolute block index
    uint64_t inode_bitmap_blocks; // = 1
    uint64_t data_bitmap_start;   // absolute block index
    uint64_t data_bitmap_blocks;  // = 1
    uint64_t inode_table_start;   // absolute block index
    uint64_t inode_table_blocks;  // ceil(inode_count * 128 / 4096)
    uint64_t data_region_start;   // absolute block index
    uint64_t data_region_blocks;  // remaining blocks
    uint64_t root_inode;          // = 1
    uint64_t mtime_epoch;         // build time (epoch seconds)
    uint32_t flags;               // 0
    uint32_t checksum;            // crc32(superblock[0..4091])
} superblock_t;
#pragma pack(pop)
_Static_assert(sizeof(superblock_t) == 116, "superblock must fit in one block");

#pragma pack(push,1)
typedef struct {
    // ===== inode (128 bytes; inode_crc last) =====
    uint16_t mode;        // 16-bit
    uint16_t links;       // 16-bit link count
    uint32_t uid;         // default 0
    uint32_t gid;         // default 0
    uint64_t size_bytes;  // file size
    uint64_t atime;       // epoch
    uint64_t mtime;       // epoch
    uint64_t ctime;       // epoch
    uint32_t direct[DIRECT_MAX]; // 12 direct block absolute numbers
    uint32_t reserved_0;  // 0
    uint32_t reserved_1;  // 0
    uint32_t reserved_2;  // 0
    uint32_t proj_id;     // 11
    uint32_t uid16_gid16; // 0
    uint64_t xattr_ptr;   // 0
    // must be last
    uint64_t inode_crc;   // low 4 bytes = crc32 of [0..119], upper 4 bytes 0
} inode_t;
#pragma pack(pop)
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");

#pragma pack(push,1)
typedef struct {
    uint32_t inode_no;  // 0 if free
    uint8_t  type;      // 1=file, 2=dir
    char     name[58];  // not necessarily NUL-terminated; pad with zeros
    uint8_t  checksum;  // XOR of bytes 0..62
} dirent64_t;
#pragma pack(pop)
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");

// Finalizers (as specified; checksum last)
static uint32_t superblock_crc_finalize(superblock_t *sb) {
    uint32_t prev = sb->checksum;
    sb->checksum = 0;
    uint8_t buf[BS]; memset(buf, 0, sizeof(buf));
    memcpy(buf, sb, sizeof(*sb));
    uint32_t s = crc32(buf, BS - 4);
    sb->checksum = s;
    (void)prev;
    return s;
}
static void inode_crc_finalize(inode_t* ino){
    uint8_t tmp[INODE_SIZE]; memcpy(tmp, ino, INODE_SIZE);
    memset(&tmp[120], 0, 8);
    uint32_t c = crc32(tmp, 120);
    ino->inode_crc = (uint64_t)c;
}
static void dirent_checksum_finalize(dirent64_t* de) {
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];
    de->checksum = x;
}

// =============== bitmap helpers (bit 0 = first object) =================
static inline void bm_set(uint8_t* bm, uint64_t idx){
    bm[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
}
static inline int bm_get(const uint8_t* bm, uint64_t idx){
    return (bm[idx >> 3] >> (idx & 7u)) & 1u;
}

// ======================= CLI parsing ==========================
typedef struct {
    const char* image;
    uint64_t size_kib;
    uint64_t inodes;
} cli_t;

static void usage(const char* prog){
    fprintf(stderr,
        "Usage: %s --image <out.img> --size-kib <180..4096, multiple of 4> --inodes <128..512>\n",
        prog);
}

static int parse_cli(int argc, char** argv, cli_t* o){
    memset(o, 0, sizeof(*o));
    for (int i=1;i<argc;i++){
        if (!strcmp(argv[i], "--image") && i+1<argc)       o->image = argv[++i];
        else if (!strcmp(argv[i], "--size-kib") && i+1<argc) o->size_kib = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--inodes") && i+1<argc)   o->inodes = strtoull(argv[++i], NULL, 10);
        else { usage(argv[0]); return -1; }
    }
    if (!o->image || !o->size_kib || !o->inodes) { usage(argv[0]); return -1; }
    if (o->size_kib < 180 || o->size_kib > 4096 || (o->size_kib % 4)!=0){
        fprintf(stderr, "Error: --size-kib must be in [180..4096] and multiple of 4\n");
        return -1;
    }
    if (o->inodes < 128 || o->inodes > 512){
        fprintf(stderr, "Error: --inodes must be in [128..512]\n");
        return -1;
    }
    return 0;
}

// ======================= main ==========================
int main(int argc, char** argv) {
    crc32_init();

    cli_t cli;
    if (parse_cli(argc, argv, &cli) != 0) return 2;

    // derived counts
    const uint64_t total_bytes  = cli.size_kib * 1024ull;
    const uint64_t total_blocks = total_bytes / BS;

    // Filesystem layout
    const uint64_t inode_tbl_blocks = div_round_up_u64(cli.inodes * INODE_SIZE, BS);   
    const uint64_t fixed = 1 + 1 + 1 + inode_tbl_blocks;
    // fixed blocks before data region
    if (total_blocks <= fixed){
        fprintf(stderr, "Error: image too small for requested inode count (need > %" PRIu64 " blocks)\n", fixed);
        return 3;
    }
    const uint64_t data_blocks = total_blocks - fixed;


    // Allocate memory buffers. FS needs metadata in memory to prepare img
    uint8_t* inode_bitmap = (uint8_t*)calloc(1, BS);
    uint8_t* data_bitmap  = (uint8_t*)calloc(1, BS);
    uint8_t* inode_table  = (uint8_t*)calloc(inode_tbl_blocks, BS);
    uint8_t* zeroblk      = (uint8_t*)calloc(1, BS);
    if (!inode_bitmap || !data_bitmap || !inode_table || !zeroblk){
        fprintf(stderr, "Error: OOM\n"); return 4;
    }

    // build superblock
    superblock_t sb;
    memset(&sb, 0, sizeof(sb));
    sb.magic = 0x4D565346u; // 'MVSF'
    sb.version = 1u;
    sb.block_size = BS;
    sb.total_blocks = total_blocks;
    sb.inode_count = cli.inodes;
    sb.inode_bitmap_start = 1;
    sb.inode_bitmap_blocks = 1;
    sb.data_bitmap_start = 2;
    sb.data_bitmap_blocks = 1;
    sb.inode_table_start = 3;
    sb.inode_table_blocks = inode_tbl_blocks;
    sb.data_region_start = 3 + inode_tbl_blocks;
    sb.data_region_blocks = data_blocks;
    sb.root_inode = ROOT_INO;
    sb.mtime_epoch = (uint64_t)time(NULL);
    sb.flags = 0;
    superblock_crc_finalize(&sb);

    // allocate root inode (#1) and its first data block in bitmaps
    // inode bitmap bit 0 -> inode #1
    bm_set(inode_bitmap, 0);
    // data bitmap bit 0 -> first data block within data region (absolute block = data_region_start + 0)
    bm_set(data_bitmap, 0);

    // build root inode in inode table
    // inode table is an array of 128B records; root is index 0
    inode_t root;
    memset(&root, 0, sizeof(root));
    root.mode  = (uint16_t)MODE_DIR;
    root.links = 2; // "." and ".."
    root.uid = 0;
    root.gid = 0;
    // it owns one data block; its directory content initially has 2 entries (2*64 = 128 bytes)
    root.size_bytes = 2 * DIR_ENTRY_SIZE;
    uint64_t now = (uint64_t)time(NULL);
    root.atime = now; root.mtime = now; root.ctime = now;
    // direct pointers are absolute block numbers
    memset(root.direct, 0, sizeof(root.direct));
    root.direct[0] = (uint32_t)(sb.data_region_start + 0); // first data block
    root.reserved_0 = 0; root.reserved_1 = 0; root.reserved_2 = 0;
    root.proj_id = 11u;       // per user
    root.uid16_gid16 = 0u;
    root.xattr_ptr = 0u;
    inode_crc_finalize(&root);
    memcpy(inode_table + 0 * INODE_SIZE, &root, sizeof(root));

    // initialize the directory block (two entries: "." and "..")
    uint8_t dirblk[BS]; memset(dirblk, 0, sizeof(dirblk));
    dirent64_t de;
    memset(&de, 0, sizeof(de));

    // "."
    de.inode_no = ROOT_INO;
    de.type = DTYPE_DIR;
    memset(de.name, 0, sizeof(de.name));
    de.name[0] = '.'; // fill; remaining bytes zero
    dirent_checksum_finalize(&de);
    memcpy(dirblk + 0 * sizeof(dirent64_t), &de, sizeof(de));

    // ".."
    memset(&de, 0, sizeof(de));
    de.inode_no = ROOT_INO;
    de.type = DTYPE_DIR;
    de.name[0] = '.';
    de.name[1] = '.';
    dirent_checksum_finalize(&de);
    memcpy(dirblk + 1 * sizeof(dirent64_t), &de, sizeof(de));

    // create output file
    FILE* f = fopen(cli.image, "wb");
    if (!f){
        fprintf(stderr, "Error: cannot open '%s' for writing: %s\n", cli.image, strerror(errno));
        return 5;
    }

    // write superblock (block 0)
    uint8_t blk0[BS]; memset(blk0, 0, sizeof(blk0));
    memcpy(blk0, &sb, sizeof(sb));
    if (fwrite(blk0, 1, BS, f) != BS){ fprintf(stderr, "Error: write superblock\n"); fclose(f); return 6; }

    // inode bitmap (block 1)
    if (fwrite(inode_bitmap, 1, BS, f) != BS){ fprintf(stderr, "Error: write inode bitmap\n"); fclose(f); return 6; }

    // data bitmap (block 2)
    if (fwrite(data_bitmap, 1, BS, f) != BS){ fprintf(stderr, "Error: write data bitmap\n"); fclose(f); return 6; }

    // inode table blocks
    size_t it_sz = inode_tbl_blocks * BS;
    if (fwrite(inode_table, 1, it_sz, f) != it_sz){ fprintf(stderr, "Error: write inode table\n"); fclose(f); return 6; }

    // data region: first block is root dir; rest zero
    if (fwrite(dirblk, 1, BS, f) != BS){ fprintf(stderr, "Error: write root dir block\n"); fclose(f); return 6; }
    // remaining data blocks - 1
    for (uint64_t i=1;i<data_blocks;i++){
        if (fwrite(zeroblk, 1, BS, f) != BS){ fprintf(stderr, "Error: write data padding\n"); fclose(f); return 6; }
    }

    fclose(f);
    printf("Filesystem created successfully!\n");
    printf("Image name: %s\n", cli.image);
    printf("Size: %" PRIu64 " KB (%" PRIu64 " blocks)\n", cli.size_kib, total_blocks);
    printf("Inodes: %" PRIu64 " (table uses %" PRIu64 " blocks)\n", cli.inodes, inode_tbl_blocks);
    printf("Data region starts at block %" PRIu64 " with %" PRIu64 " blocks\n",
        sb.data_region_start, sb.data_region_blocks);
    printf("Root directory (inode %u) initialized with entries '.' and '..'\n", ROOT_INO);
    free(inode_bitmap); free(data_bitmap); free(inode_table); free(zeroblk);

    // success
    return 0;
}
