#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "bitmap.h"
#include "dir.h"
#include "inode.h"
#include "fs_utils.h"
#include "superblock.h"

#define VERSION "0.0.1"

/* command line options */
static int opt_flag_f = 0;

/* define usage function */
static void usage(void) {
    printf(
        "fsck - Version %s\n"
        "usage: fsck.pangya -f|--filename <PangYa filesystem disk image filename>\n"
        "                   [-h|--help]\n", VERSION
    );
}

static void print_error_stats(unsigned int error_count) {
    printf("Error Count: %u\n", error_count);
}

static void print_fatal_stats(unsigned int fatal_count) {
    printf("Fatal Count: %u\n", fatal_count);
}

static void check_superblock(struct superblock *input_super_block, unsigned int *error_count, unsigned int *fatal_count) {
    /* check number of blocks for inode bitmap */
    uint32_t report_inode_bitmap_block_size;
    report_inode_bitmap_block_size = get_inode_bitmap_block_size(input_super_block->s_ninodes);
    if (report_inode_bitmap_block_size != input_super_block->s_inode_map_size) {
        fprintf(stderr, "ERROR: number of blocks for inode bitmap does not match superblock record: %" PRIu32 " [report] <=> [superblock] %" PRIu32 "\n", report_inode_bitmap_block_size, input_super_block->s_inode_map_size);

        ++(*fatal_count);
    }

    /* check number of blocks for block bitmap */
    uint32_t report_block_bitmap_block_size;
    report_block_bitmap_block_size = get_block_bitmap_block_size(input_super_block->s_fsize);
    if (report_block_bitmap_block_size != input_super_block->s_block_map_size) {
        fprintf(stderr, "ERROR: number of blocks for block bitmap does not match superblock record: %" PRIu32 " [report] <=> [superblock] %" PRIu32 "\n", report_block_bitmap_block_size, input_super_block->s_block_map_size);

        ++(*fatal_count);
    }

    /* check read-only flag */
    if (input_super_block->s_ronly != READ_WRITE && input_super_block->s_ronly != READ_ONLY) {
        fprintf(stderr, "ERROR: read-only flag is invalid\n");

        ++(*error_count);
    }

    /* check last update timestamp */
    if (input_super_block->s_time <= 0) {
        fprintf(stderr, "ERROR: last update timestamp is invalid\n");

        ++(*error_count);
    }
}

static void check_inode_dirent(int input_disk_image_fd, struct superblock *input_super_block, unsigned int *error_count) {
    struct disk_inode inode;
    int ret_read_disk_inode;
    uint32_t inode_number;
    uint32_t dentry_inode_number;
    uint32_t block_number;
    uint8_t logical_block_number;
    size_t dirent_index;
    size_t dirent_entries = get_dirent_per_block();
    struct dirent dirent_entries_buffer[dirent_entries];
    int ret_bitmap_get;

    for (inode_number = 1; inode_number < input_super_block->s_ninodes; ++inode_number) {
        ret_read_disk_inode = read_disk_inode(input_disk_image_fd, input_super_block, inode_number, &inode);
        if (ret_read_disk_inode < 0) {
            continue;
        }

        if (inode.i_mode == (IALLOC | IFDIR)) {
            /* iterate each data block in inode.i_addr[] */
            for (logical_block_number = 0; logical_block_number < NDIRECT; ++logical_block_number) {
                block_number = inode.i_addr[logical_block_number];

                if (block_number == 0) {
                    /* filesystem does not support sparse file but it is possible block number is corrupted */
                    continue;
                }

                /* get dirent entry. skip if cannot read from block */
                if (read_block(input_disk_image_fd, block_number, dirent_entries_buffer, sizeof(dirent_entries_buffer), 0) < 0) {
                    continue;
                }

                /* read dirent entries */
                for (dirent_index = 0; dirent_index < dirent_entries; ++dirent_index) {
                    dentry_inode_number = dirent_entries_buffer[dirent_index].inode_number;

                    if (dentry_inode_number >= input_super_block->s_ninodes) {
                        fprintf(stderr, "ERROR: invalid directory reference to inode %" PRIu32 "\n", dentry_inode_number);

                        ++(*error_count);

                        continue;
                    }

                    ret_bitmap_get = bitmap_get(input_disk_image_fd, input_super_block, dentry_inode_number, INODE_BITMAP);

                    if (ret_bitmap_get == 0) {
                        fprintf(stderr, "ERROR: inode %" PRIu32 " is referenced but marked free on inode bitmap\n", dentry_inode_number);

                        ++(*error_count);
                    }
                }
            }
        }
    }
}

static void check_inode_link_count(int input_disk_image_fd, struct superblock *input_super_block, unsigned int *error_count) {
    /* inode link count map from superblock information */
    uint16_t inode_nlink_map[input_super_block->s_ninodes];
    memset(inode_nlink_map, 0, input_super_block->s_ninodes * sizeof(uint16_t));

    /* dirent map. in dirent map, 1 indicates inode exists. no check on dirent link count yet */
    uint16_t dirent_map[input_super_block->s_ninodes];
    memset(dirent_map, 0, input_super_block->s_ninodes * sizeof(uint16_t));

    /* fill out link count map based on each inode, skip reserved inode 0 */
    struct disk_inode inode;
    int ret_read_disk_inode;
    uint32_t inode_number;
    uint32_t dentry_inode_number;
    uint32_t block_number;
    uint8_t logical_block_number;
    size_t dirent_index;
    size_t dirent_entries = get_dirent_per_block();
    struct dirent dirent_entries_buffer[dirent_entries];

    /* construct link count map and dirent map */
    for (inode_number = 1; inode_number < input_super_block->s_ninodes; ++inode_number) {
        ret_read_disk_inode = read_disk_inode(input_disk_image_fd, input_super_block, inode_number, &inode);
        if (ret_read_disk_inode < 0) {
            continue;
        }

        inode_nlink_map[inode_number] = inode.i_nlink;

        if (inode.i_mode == (IALLOC | IFDIR)) {
            /* iterate each data block in inode.i_addr[] */
            for (logical_block_number = 0; logical_block_number < NDIRECT; ++logical_block_number) {
                block_number = inode.i_addr[logical_block_number];

                if (block_number == 0) {
                    /* filesystem does not support sparse file but it is possible block number is corrupted */
                    continue;
                }

                /* get dirent entry. skip if cannot read from block */
                if (read_block(input_disk_image_fd, block_number, dirent_entries_buffer, sizeof(dirent_entries_buffer), 0) < 0) {
                    continue;
                }

                /* read dirent entries */
                for (dirent_index = 0; dirent_index < dirent_entries; ++dirent_index) {
                    dentry_inode_number = dirent_entries_buffer[dirent_index].inode_number;

                    if (dentry_inode_number >= input_super_block->s_ninodes) {
                        fprintf(stderr, "ERROR: invalid directory reference to inode %" PRIu32 "\n", dentry_inode_number);

                        ++(*error_count);

                        continue;
                    }

                    if (dirent_entries_buffer[dirent_index].inode_number != 0) {
                        dirent_map[dirent_entries_buffer[dirent_index].inode_number] = 1;
                    }
                }
            }
        }
    }

    /* compare link count map and dirent map */
    for (inode_number = 1; inode_number < input_super_block->s_ninodes; ++inode_number) {
        /* report error if inode has link count in link count map but stored 0 in dirent map */
        if (inode_nlink_map[inode_number] > 0 && dirent_map[inode_number] == 0) {
            fprintf(stderr, "ERROR: inode %" PRIu32 " has %" PRIu16 " link(s) but not exist in any directories\n", inode_number, inode_nlink_map[inode_number]);

            ++(*error_count);
        }
    }
}

static void check_inode_root_inode(int input_disk_image_fd, struct superblock *input_super_block, unsigned int *error_count) {
    struct disk_inode inode;

    int ret_read_disk_inode = read_disk_inode(input_disk_image_fd, input_super_block, ROOT_INODE, &inode);
    if (ret_read_disk_inode < 0) {
        fprintf(stderr, "ERROR: failed to read root inode\n");

        ++(*error_count);
    } else {
        /* root inode must be allocated and in directory type */
        if (inode.i_mode != (IALLOC | IFDIR)) {
            fprintf(stderr, "ERROR: root inode is invalid\n");

            ++(*error_count);
        }
    }
}


static void check_inode(int input_disk_image_fd, struct superblock *input_super_block, unsigned int *error_count) {
    int32_t superblock_used_inodes = count_bits(input_disk_image_fd, input_super_block, INODE_BITMAP);
    if (superblock_used_inodes < 0) {
        fprintf(stderr, "ERROR: failed to count inode bitmap bits\n");

        ++(*error_count);

        return;
    }

    /* inode number 0 is reserved */
    int32_t scan_used_inodes = 1;

    /* scan each inode, starts with inode number 1 as inode number 0 is reserved */
    int ret_read_disk_inode;
    struct disk_inode inode;

    for (uint32_t inode_number = 1; inode_number < input_super_block->s_ninodes; ++inode_number) {
        ret_read_disk_inode = read_disk_inode(input_disk_image_fd, input_super_block, inode_number, &inode);
        if (ret_read_disk_inode < 0) {
            ++(*error_count);

            continue;
        }

        /* check inode format */
        if (inode.i_mode != 0 && inode.i_mode != (IALLOC | IFREG) && inode.i_mode != (IALLOC | IFDIR)) {
            fprintf(stderr, "ERROR: inode %" PRIu32 " is in invalid mode\n", inode_number);

            ++(*error_count);
        }

        if (inode.i_size0 > NDIRECT * BLOCKSIZE) {
            fprintf(stderr, "ERROR: inode %" PRIu32 " has invalid file size: %" PRIu32 "\n", inode_number, inode.i_size0);

            ++(*error_count);
        }

        /* check used inode consistency */
        int bitmap_bit = bitmap_get(input_disk_image_fd, input_super_block, inode_number, INODE_BITMAP);
        if (bitmap_bit < 0) {
            ++(*error_count);

            continue;
        }

        if (bitmap_bit == 1) {
            if ((inode.i_mode & IALLOC) != 0) {
                ++scan_used_inodes;
            } else {
                fprintf(stderr, "ERROR: inode %" PRIu32 " in inode bitmap is allocated but inode itself is not allocated\n", inode_number);

                ++(*error_count);
            }
        } else {
            if ((inode.i_mode & IALLOC) != 0) {
                ++scan_used_inodes;
                fprintf(stderr, "ERROR: inode %" PRIu32 " in inode bitmap is not allocated but inode itself is allocated\n", inode_number);

                ++(*error_count);
            }
        }
    }

    /* compare number of scanned used inodes and used inodes from superblock */
    if (superblock_used_inodes != scan_used_inodes) {
        fprintf(stderr, "ERROR: number of used inodes in superblock inode bitmap does not match number of used inodes in scanned inodes: %" PRId32 " [report] <=> [superblock] %" PRId32 "\n", scan_used_inodes, superblock_used_inodes);

        ++(*error_count);
    }

    /* check root inode */
    check_inode_root_inode(input_disk_image_fd, input_super_block, error_count);

    /* check dirent and bitmap consistency */
    check_inode_dirent(input_disk_image_fd, input_super_block, error_count);

    /* check non-0 link count in inode but no inode reference in dirent */
    check_inode_link_count(input_disk_image_fd, input_super_block, error_count);
}

static void check_block_free(int input_disk_image_fd, struct superblock *input_super_block, unsigned int *error_count) {
    uint32_t block_use_map[input_super_block->s_fsize];
    memset(block_use_map, 0, input_super_block->s_fsize * sizeof(uint32_t));

    uint8_t logical_block_number;
    uint32_t block_number;
    uint32_t inode_number;
    uint32_t data_block_start = 2 + input_super_block->s_inode_map_size + input_super_block->s_block_map_size + input_super_block->s_isize;
    struct disk_inode inode;
    int ret_read_disk_inode;
    uint32_t index;

    /* iterate each inode to construct disk block use map. 1 indicates block is in ise */
    for (inode_number = 1; inode_number < input_super_block->s_ninodes; ++inode_number) {
        ret_read_disk_inode = read_disk_inode(input_disk_image_fd, input_super_block, inode_number, &inode);
        if (ret_read_disk_inode < 0) {
            continue;
        }

        if ((inode.i_mode & IALLOC) != 0) {
            for (logical_block_number = 0; logical_block_number < NDIRECT; ++logical_block_number) {
                block_number = inode.i_addr[logical_block_number];

                if (block_number == 0) {
                    continue;
                }

                if (badblock(input_super_block, block_number) > 0) {
                    fprintf(stderr, "ERROR: logical block number %" PRIu8 " has invalid block number %" PRIu32 " in inode %" PRIu32 "\n", logical_block_number, block_number, inode_number);

                    ++(*error_count);

                    continue;
                }

                block_use_map[block_number] = 1;
            }
        }
    }

    /* check if block is in use but free in block bitmap */
    for (index = data_block_start; index < input_super_block->s_fsize; ++index) {
        if (block_use_map[index] == 1 && bitmap_get(input_disk_image_fd, input_super_block, index, BLOCK_BITMAP) == 0) {
            fprintf(stderr, "ERROR: block number %" PRIu32 " is in use but marked free in block bitmap\n", index);

            ++(*error_count);
        }

    }

    /* check if use block in block bitmap but not in use */
    for (index = data_block_start; index < input_super_block->s_fsize; ++index) {
        if (block_use_map[index] == 0 && bitmap_get(input_disk_image_fd, input_super_block, index, BLOCK_BITMAP) == 1) {
            fprintf(stderr, "ERROR: block number %" PRIu32 " marked use in block bitmap but not in use\n", index);

            ++(*error_count);
        }
    }
}

static void check_block_dup_block(int input_disk_image_fd, struct superblock *input_super_block, unsigned int *error_count) {
    uint32_t block_dup_map[input_super_block->s_fsize];
    memset(block_dup_map, 0, input_super_block->s_fsize * sizeof(uint32_t));

    uint8_t logical_block_number;
    uint32_t block_number;
    uint32_t inode_number;
    struct disk_inode inode;
    int ret_read_disk_inode;

    /* iterate each inode to construct disk block map with reference count */
    for (inode_number = 1; inode_number < input_super_block->s_ninodes; ++inode_number) {
        ret_read_disk_inode = read_disk_inode(input_disk_image_fd, input_super_block, inode_number, &inode);
        if (ret_read_disk_inode < 0) {
            continue;
        }

        if ((inode.i_mode & IALLOC) != 0) {
            for (logical_block_number = 0; logical_block_number < NDIRECT; ++logical_block_number) {
                block_number = inode.i_addr[logical_block_number];

                if (block_number == 0) {
                    continue;
                }

                if (badblock(input_super_block, block_number) > 0) {
                    fprintf(stderr, "ERROR: logical block number %" PRIu8 " has invalid block number %" PRIu32 " in inode %" PRIu32 "\n", logical_block_number, block_number, inode_number);

                    ++(*error_count);

                    continue;
                }

                ++block_dup_map[block_number];
            }
        }
    }

    /* check if any duplicated block exists */
    for (uint32_t index = 1; index < input_super_block->s_fsize; ++index) {
        if (block_dup_map[index] > 1) {
            fprintf(stderr, "ERROR: block number %" PRIu32 " is duplicated block in inode\n", index);

            ++(*error_count);
        }
    }
}

static void check_block(int input_disk_image_fd, struct superblock *input_super_block, unsigned int *error_count) {
    /* check duplicated blocks */
    check_block_dup_block(input_disk_image_fd, input_super_block, error_count);

    /* check block free status */
    check_block_free(input_disk_image_fd, input_super_block, error_count);
}

int main(int argc, char *argv[]) {
    /* define command line options */
    char *short_opts = "f:h";
    struct option long_opts[] = {
        {"filename", required_argument, NULL, 'f'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };

    char filename[PATH_MAX];
    int disk_image_fd = -1;
    struct superblock sb;
    memset(&sb, 0, sizeof(struct superblock));

    /* error and fatal counts */
    unsigned int superblock_error = 0;
    unsigned int superblock_fatal = 0;
    unsigned int inode_error = 0;
    unsigned int block_error = 0;
    unsigned int total_failure = 0;

    /* suppress default getopt error messages */
    opterr = 0;
    int c;

    while (1) {
        c = getopt_long(argc, argv, short_opts, long_opts, NULL);

        if (c < 0) {
            break;
        }

        switch (c) {
            case 'f':
                strcpy(filename, optarg);
                opt_flag_f = 1;

                break;
            case 'h':
                usage();
                exit(EXIT_SUCCESS);
            case '?':
                fprintf(stderr, "ERROR: Unknown option\n\n");
                usage();
                exit(EXIT_FAILURE);
            default:
                fprintf(stderr, "ERROR: Unimplemented option\n\n");
                usage();
                exit(EXIT_FAILURE);
        }
    }

    /* check if necessary options are specified */
    if (!opt_flag_f) {
        usage();
        exit(EXIT_FAILURE);
    }

    /* open disk image file */
    disk_image_fd = open(filename, O_RDONLY);
    if (disk_image_fd < 0) {
        fprintf(stderr, "ERROR: failed to open disk image file %s: %s\n", filename, strerror(errno));
        goto error_handler;
    }

    /* read superblock */
    int ret_read_superblock = read_superblock(disk_image_fd, &sb);
    if (ret_read_superblock < 0) {
        fprintf(stderr, "ERROR: failed to read superblock from disk image file %s\n", filename);
        goto error_handler;
    }

    /*
     * fsck check procedure
     * 1. superblock check
     *   + magic number check has been included in read_superblock() function, no magic number check in this utility
     * 2. inode check
     * 3. disk block check
     *
    */

    /* superblock check */
    printf("===== SUPERBLOCK CHECK =====\n");
    check_superblock(&sb, &superblock_error, &superblock_fatal);
    printf("\n");
    print_error_stats(superblock_error);
    print_fatal_stats(superblock_fatal);

    /* bail out if any fatal is found in superblock check stage. filesystem layout is broken */
    if (superblock_fatal > 0) {
        fprintf(stderr, "ERROR: superblock has fatal failure(s), cannot move forward\n");
        exit(EXIT_FAILURE);
    }

    /* inode check */
    printf("\n===== INODE CHECK =====\n");
    check_inode(disk_image_fd, &sb, &inode_error);
    printf("\n");
    print_error_stats(inode_error);

    /* disk block check */
    printf("\n===== DISK BLOCK CHECK =====\n");
    check_block(disk_image_fd, &sb, &block_error);
    printf("\n");
    print_error_stats(block_error);

    total_failure = superblock_error + inode_error + block_error;

    close(disk_image_fd);

    if (total_failure > 0) {
        exit(EXIT_FAILURE);
    }

    exit(EXIT_SUCCESS);

error_handler:
    if (disk_image_fd >= 0) {
        close(disk_image_fd);
    }

    exit(EXIT_FAILURE);
}
