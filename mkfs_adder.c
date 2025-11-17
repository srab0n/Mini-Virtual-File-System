
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>

#define BS 4096u
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12 
// Each inode has 12 direct block pointers.
#define DIR_ENTRY_SIZE 64

// Modes (octal per spec)
#define MODE_FILE  0100000u 
// standard values used in all Unix-like filesystems to mark the type of the file.
#define MODE_DIR   0040000u

// dirent types
#define DTYPE_FILE 1u
#define DTYPE_DIR  2u

// ================= CRC32 =================
uint32_t CRC32_TAB[256];
void crc32_init(void){
    for (uint32_t i=0;i<256;i++){
        uint32_t c=i;
        for(int j=0;j<8;j++) c = (c&1)?(0xEDB88320u^(c>>1)):(c>>1);
        CRC32_TAB[i]=c;
    }
}
uint32_t crc32(const void* data, size_t n){
    const uint8_t* p=(const uint8_t*)data; uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;i++) c = CRC32_TAB[(c^p[i])&0xFF] ^ (c>>8);
    return c ^ 0xFFFFFFFFu;
}

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;               // 0x4D565346
    uint32_t version;             // 1
    uint32_t block_size;          // 4096
    uint64_t total_blocks;
    uint64_t inode_count;
    uint64_t inode_bitmap_start;
    uint64_t inode_bitmap_blocks; // 1
    uint64_t data_bitmap_start;
    uint64_t data_bitmap_blocks;  // 1
    uint64_t inode_table_start;
    uint64_t inode_table_blocks;
    uint64_t data_region_start;
    uint64_t data_region_blocks;
    uint64_t root_inode;          // 1
    uint64_t mtime_epoch;         // build time
    uint32_t flags;               // 0
    uint32_t checksum;            // crc32(superblock[0..4091])
} superblock_t;
#pragma pack(pop)
_Static_assert(sizeof(superblock_t) == 116, "superblock must fit in one block");

#pragma pack(push,1)
typedef struct {
    uint16_t mode;
    uint16_t links;
    uint32_t uid;
    uint32_t gid;
    uint64_t size_bytes;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t direct[DIRECT_MAX];
    uint32_t reserved_0;
    uint32_t reserved_1;
    uint32_t reserved_2;
    uint32_t proj_id;
    uint32_t uid16_gid16;
    uint64_t xattr_ptr;
    uint64_t inode_crc;
} inode_t;
#pragma pack(pop)
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");

#pragma pack(push,1)
typedef struct {
    uint32_t inode_no;  // 0 if free
    uint8_t  type;      // 1=file, 2=dir
    char     name[58];  // padded with zeros
    uint8_t  checksum;  // XOR of bytes 0..62
} dirent64_t;
#pragma pack(pop)
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");

// Finalizers
static uint32_t superblock_crc_finalize(superblock_t *sb) {
    sb->checksum = 0;
    uint8_t buf[BS]; memset(buf, 0, sizeof(buf));
    memcpy(buf, sb, sizeof(*sb));
    uint32_t s = crc32(buf, BS - 4);
    sb->checksum = s;
    return s;
}
void inode_crc_finalize(inode_t* ino){
    uint8_t tmp[INODE_SIZE]; memcpy(tmp, ino, INODE_SIZE);
    memset(&tmp[120], 0, 8);
    uint32_t c = crc32(tmp, 120);
    ino->inode_crc = (uint64_t)c;
}
void dirent_checksum_finalize(dirent64_t* de) {
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];
    de->checksum = x;
}

// bitmaps
static inline int bm_get(const uint8_t* bm, uint64_t idx){
    return (bm[idx >> 3] >> (idx & 7u)) & 1u;
}
static inline void bm_set(uint8_t* bm, uint64_t idx){
    bm[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
}

// ceil division
static inline uint64_t div_round_up_u64(uint64_t a, uint64_t b){ return (a + b - 1) / b; }

// ================ CLI parsing ================
typedef struct {
    const char* input;
    const char* output;
    const char* file;
} cli_t;

static void usage(const char* prog){
    fprintf(stderr, "Usage: %s --input <in.img> --output <out.img> --file <file>\n", prog);
}
static int parse_cli(int argc, char** argv, cli_t* o){
    memset(o, 0, sizeof(*o));
    for (int i=1;i<argc;i++){
        if (!strcmp(argv[i], "--input") && i+1<argc)  o->input = argv[++i];
        else if (!strcmp(argv[i], "--output") && i+1<argc) o->output = argv[++i];
        else if (!strcmp(argv[i], "--file") && i+1<argc)   o->file = argv[++i];
        else { usage(argv[0]); return -1; }
    }
    if (!o->input || !o->output || !o->file){ usage(argv[0]); return -1; }
    return 0;
}

// ================ read/write helpers =================
static int read_block(FILE* f, uint64_t blkno, void* buf){
    if (fseeko(f, (off_t)(blkno * (uint64_t)BS), SEEK_SET)!=0) return -1;
    size_t r = fread(buf, 1, BS, f);
    return (r==BS)?0:-1;
}
static int write_block(FILE* f, uint64_t blkno, const void* buf){
    if (fseeko(f, (off_t)(blkno * (uint64_t)BS), SEEK_SET)!=0) return -1;
    size_t w = fwrite(buf, 1, BS, f);
    return (w==BS)?0:-1;
}

// setup and parse cli
int main(int argc, char** argv) {
    crc32_init();

    cli_t cli;
    if (parse_cli(argc, argv, &cli)!=0) return 2;

    // open input disk img
    FILE* fin = fopen(cli.input, "rb");
    if (!fin){ fprintf(stderr, "Error: cannot open input '%s': %s\n", cli.input, strerror(errno)); return 3; }

    // read and verify superblock
    uint8_t blk0[BS];
    if (fread(blk0, 1, BS, fin) != BS){ fprintf(stderr, "Error: failed to read superblock\n"); fclose(fin); return 4; }
    superblock_t sb; memset(&sb, 0, sizeof(sb)); memcpy(&sb, blk0, sizeof(sb));

    if (sb.magic != 0x4D565346u || sb.version != 1u || sb.block_size != BS){
        fprintf(stderr, "Error: invalid MiniVSFS image (bad magic/version/block size)\n");
        fclose(fin); return 5;
    }

    // We don't change the superblock for add; we will preserve it.

    // read bitmaps
    uint8_t inode_bm[BS]; uint8_t data_bm[BS];
    if (read_block(fin, sb.inode_bitmap_start, inode_bm)!=0){ fprintf(stderr, "Error: read inode bitmap\n"); fclose(fin); return 6; }
    if (read_block(fin, sb.data_bitmap_start, data_bm)!=0){ fprintf(stderr, "Error: read data bitmap\n"); fclose(fin); return 6; }

    // read inode table
    const uint64_t it_blocks = sb.inode_table_blocks;
    uint8_t* inode_table = (uint8_t*)malloc(it_blocks * BS);
    if (!inode_table){ fprintf(stderr, "Error: OOM\n"); fclose(fin); return 7; }
    if (fseeko(fin, (off_t)(sb.inode_table_start * (uint64_t)BS), SEEK_SET)!=0){
        fprintf(stderr, "Error: seek inode table\n"); free(inode_table); fclose(fin); return 7;
    }
    if (fread(inode_table, 1, it_blocks*BS, fin) != it_blocks*BS){
        fprintf(stderr, "Error: read inode table\n"); free(inode_table); fclose(fin); return 7;
    }

    // read root directory block (assume first direct block is valid)
    inode_t root; memcpy(&root, inode_table + (ROOT_INO-1)*INODE_SIZE, sizeof(root));
    if ((root.mode & MODE_DIR) != MODE_DIR){
        fprintf(stderr, "Error: root inode is not a directory\n"); free(inode_table); fclose(fin); return 8;
    }
    uint32_t root_data_abs = root.direct[0];
    if (!root_data_abs){
        fprintf(stderr, "Error: root has no data block\n"); free(inode_table); fclose(fin); return 8;
    }
    uint8_t root_dirblk[BS];
    if (read_block(fin, root_data_abs, root_dirblk)!=0){
        fprintf(stderr, "Error: read root dir block\n"); free(inode_table); fclose(fin); return 8;
    }

    // load host file (the one i want to add)
    struct stat st;
    if (stat(cli.file, &st)!=0 || !S_ISREG(st.st_mode)){
        fprintf(stderr, "Error: file '%s' not found or not a regular file\n", cli.file);
        free(inode_table); fclose(fin); return 9;
    }
    uint64_t fsize = (uint64_t)st.st_size;
    uint64_t need_blocks = (fsize==0)?1:((fsize + BS - 1)/BS);
    if (need_blocks > DIRECT_MAX){
        fprintf(stderr, "Error: file too large (%" PRIu64 " blocks), limit is %d (no indirect)\n",
                need_blocks, DIRECT_MAX);
        free(inode_table); fclose(fin); return 10;
    }
    FILE* fsrc = fopen(cli.file, "rb");
    if (!fsrc){ fprintf(stderr, "Error: cannot open '%s'\n", cli.file); free(inode_table); fclose(fin); return 9; }

    // find a free inode (1-indexed)
    uint32_t new_ino = 0;
    for (uint64_t i=0;i<sb.inode_count;i++){
        if (!bm_get(inode_bm, i)){ new_ino = (uint32_t)(i+1); break; }
    }
    if (!new_ino){
        fprintf(stderr, "Error: no free inode slots\n");
        fclose(fsrc); free(inode_table); fclose(fin); return 11;
    }

    // find free data blocks (first-fit) inside data bitmap
    uint32_t* abs_blocks = (uint32_t*)calloc(need_blocks, sizeof(uint32_t));
    if (!abs_blocks){ fprintf(stderr, "Error: OOM\n"); fclose(fsrc); free(inode_table); fclose(fin); return 7; }
    uint64_t found = 0;
    for (uint64_t i=0;i<sb.data_region_blocks && found<need_blocks;i++){
        if (!bm_get(data_bm, i)){
            abs_blocks[found++] = (uint32_t)(sb.data_region_start + i);
        }
    }
    if (found < need_blocks){
        fprintf(stderr, "Error: not enough free data blocks\n");
        free(abs_blocks); fclose(fsrc); free(inode_table); fclose(fin); return 12;
    }

    // prepare new inode
    inode_t ino; memset(&ino, 0, sizeof(ino));
    ino.mode  = (uint16_t)MODE_FILE;
    ino.links = 1;
    ino.uid = 0; ino.gid = 0;
    ino.size_bytes = fsize;
    uint64_t now = (uint64_t)time(NULL);
    ino.atime = now; ino.mtime = now; ino.ctime = now;
    memset(ino.direct, 0, sizeof(ino.direct));
    for (uint64_t i=0;i<need_blocks;i++) ino.direct[i] = abs_blocks[i];
    ino.reserved_0 = ino.reserved_1 = ino.reserved_2 = 0;
    ino.proj_id = 11u;         // per user
    ino.uid16_gid16 = 0u;
    ino.xattr_ptr = 0u;
    inode_crc_finalize(&ino);

    // update dir entry in root (find a free 64-byte slot where inode_no==0)
    int slot = -1;
    for (int i=0;i<(int)(BS/sizeof(dirent64_t)); i++){
        dirent64_t* p = (dirent64_t*)(root_dirblk + i*sizeof(dirent64_t));
        if (p->inode_no == 0){ slot = i; break; }
    }
    if (slot < 0){
        fprintf(stderr, "Error: root directory is full (no free entries in first block)\n");
        free(abs_blocks); fclose(fsrc); free(inode_table); fclose(fin); return 13;
    }

    // fill dirent
    dirent64_t nde; memset(&nde, 0, sizeof(nde));
    nde.inode_no = new_ino;
    nde.type = DTYPE_FILE;
    // copy base filename (truncate to 58)
    const char* base = cli.file;
    const char* slash = strrchr(base, '/');
#ifdef _WIN32
    const char* bslash = strrchr(base, '\\');  
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    if (slash) base = slash + 1;
    size_t nlen = strlen(base);
    if (nlen > 58) nlen = 58;
    memcpy(nde.name, base, nlen);
    dirent_checksum_finalize(&nde);
    memcpy(root_dirblk + slot*sizeof(dirent64_t), &nde, sizeof(nde));

    root.links = (uint16_t)(root.links + 1);

    uint32_t used = 0;
    for (int i=0;i<(int)(BS/sizeof(dirent64_t)); i++){
        dirent64_t* p = (dirent64_t*)(root_dirblk + i*sizeof(dirent64_t));
        if (p->inode_no != 0) used++;
    }
    root.size_bytes = (uint64_t)used * sizeof(dirent64_t);
    root.mtime = now; root.ctime = now; // update metadata
    inode_crc_finalize(&root);
    FILE* fout = fopen(cli.output, "wb+");
    if (!fout){ fprintf(stderr, "Error: cannot open output '%s': %s\n", cli.output, strerror(errno));
        free(abs_blocks); fclose(fsrc); free(inode_table); fclose(fin); return 14; }

    // copy entire input to output
    if (fseeko(fin, 0, SEEK_SET)!=0){ fprintf(stderr, "Error: seek input\n"); goto fail; }
    uint8_t buf[64*1024];
    size_t r;
    while ((r = fread(buf, 1, sizeof(buf), fin)) > 0){
        if (fwrite(buf, 1, r, fout) != r){ fprintf(stderr, "Error: copy to output\n"); goto fail; }
    }
    if (!feof(fin)){ fprintf(stderr, "Error: read input while copying\n"); goto fail; }

    // write updated bitmaps
    // mark inode
    bm_set(inode_bm, (uint64_t)(new_ino-1));
    if (write_block(fout, sb.inode_bitmap_start, inode_bm)!=0){ fprintf(stderr, "Error: write inode bitmap\n"); goto fail; }

    // mark data blocks and write file contents
    for (uint64_t i=0;i<need_blocks;i++){
        uint32_t absb = abs_blocks[i];
        uint64_t rel = (uint64_t)absb - sb.data_region_start; // index within data region
        bm_set(data_bm, rel);

        uint8_t block[BS]; memset(block, 0, sizeof(block));
        size_t toread = (i+1<need_blocks) ? BS : (size_t)( (fsize==0)?0 : ((fsize % BS)==0? BS : (fsize % BS)) );
        if (fsize==0 && need_blocks==1) toread = 0;
        if (toread){
            size_t rr = fread(block, 1, toread, fsrc);
            if (rr != toread){ fprintf(stderr, "Error: reading source file\n"); goto fail; }
        }
        if (write_block(fout, absb, block)!=0){ fprintf(stderr, "Error: write data block\n"); goto fail; }
    }
    if (write_block(fout, sb.data_bitmap_start, data_bm)!=0){ fprintf(stderr, "Error: write data bitmap\n"); goto fail; }

    // write updated inode table entries: root and new file inode
    memcpy(inode_table + (ROOT_INO-1)*INODE_SIZE, &root, sizeof(root));
    memcpy(inode_table + (new_ino-1)*INODE_SIZE, &ino, sizeof(ino));
    if (fseeko(fout, (off_t)(sb.inode_table_start * (uint64_t)BS), SEEK_SET)!=0){ fprintf(stderr, "Error: seek inode table out\n"); goto fail; }
    if (fwrite(inode_table, 1, it_blocks*BS, fout) != it_blocks*BS){ fprintf(stderr, "Error: write inode table out\n"); goto fail; }

    // write updated root directory block
    if (write_block(fout, root_data_abs, root_dirblk)!=0){ fprintf(stderr, "Error: write root dir block\n"); goto fail; }

    // done
    fclose(fsrc); free(abs_blocks); free(inode_table); fclose(fin); fclose(fout);
    printf("File added successfully!\n");
    printf("Filename: %s\n", base);
    printf("Assigned inode: %u\n", new_ino);
    printf("Allocated data blocks: ");
    for (uint64_t i = 0; i < need_blocks; i++) {
        printf("%u", abs_blocks[i]);
        if (i + 1 < need_blocks) printf(", ");
    }
    printf("\nFile size: %" PRIu64 " bytes (%" PRIu64 " blocks)\n", fsize, need_blocks);
    printf("Updated root directory now contains %" PRIu32 " entries\n", used);
    printf("Output image written to: %s\n", cli.output);

    return 0;

fail:
    fclose(fsrc);
    free(abs_blocks);
    free(inode_table);
    fclose(fin);
    fclose(fout);
    return 15;
}

