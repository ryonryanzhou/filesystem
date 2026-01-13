#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>

#include "fs-sim.h"

Superblock superblock;
int mounted = 0;
char mounted_disk[256];
int disk_fd = -1;
int cwd_inode = 127; // represent root as 127 per spec
uint8_t buffer1024[1024];

static int get_bit(uint8_t *bits, int idx) {
    int byte = idx / 8;
    int bit_in_byte = 7 - (idx % 8);
    return (bits[byte] >> bit_in_byte) & 1;
}

static void set_bit(uint8_t *bits, int idx, int val) {
    int byte = idx / 8;
    int bit_in_byte = 7 - (idx % 8);
    if (val)
        bits[byte] |= (1 << bit_in_byte);
    else
        bits[byte] &= ~(1 << bit_in_byte);
}

static ssize_t pread_full(int fd, void *buf, size_t count, off_t offset) {
    ssize_t r = 0;
    while (r < (ssize_t)count) {
        ssize_t n = pread(fd, (char*)buf + r, count - r, offset + r);
        if (n <= 0) return (r>0)?r:n;
        r += n;
    }
    return r;
}

static ssize_t pwrite_full(int fd, const void *buf, size_t count, off_t offset) {
    ssize_t w = 0;
    while (w < (ssize_t)count) {
        ssize_t n = pwrite(fd, (const char*)buf + w, count - w, offset + w);
        if (n <= 0) return (w>0)?w:n;
        w += n;
    }
    return w;
}

void fs_mount(char *new_disk_name) {
    struct stat st;
    if (stat(new_disk_name, &st) != 0) {
        fprintf(stderr, "Error: Cannot find disk %s\n", new_disk_name);
        return;
    }

    int fd = open(new_disk_name, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "Error: Cannot find disk %s\n", new_disk_name);
        return;
    }

    Superblock sb;
    ssize_t r = pread_full(fd, &sb, sizeof(Superblock), 0);
    if (r != sizeof(Superblock)) {
        close(fd);
        fprintf(stderr, "Error: File system in %s is inconsistent (error code: 1)\n", new_disk_name);
        return;
    }

    // Consistency checks
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &sb.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) {
            int allzero = 1;
            for (int b = 0; b < 5; ++b) if (ino->name[b] != 0) allzero = 0;
            if (ino->isused_size != 0) allzero = 0;
            if (ino->start_block != 0) allzero = 0;
            if (ino->isdir_parent != 0) allzero = 0;
            if (!allzero) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 1)\n", new_disk_name);
                close(fd);
                return;
            }
        } else {
            if ((uint8_t)ino->name[0] == 0) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 1)\n", new_disk_name);
                close(fd);
                return;
            }
        }
    }

    for (int i = 0; i < 126; ++i) {
        Inode *ino = &sb.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int isdir = (ino->isdir_parent & 0x80) != 0;
        int size = ino->isused_size & 0x7F;
        int start = ino->start_block;
        if (!isdir) {
            if (!(start >= 1 && start <= 127)) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 2)\n", new_disk_name);
                close(fd);
                return;
            }
            if (size <= 0) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 2)\n", new_disk_name);
                close(fd);
                return;
            }
            int last = start + size - 1;
            if (!(last >= 1 && last <= 127)) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 2)\n", new_disk_name);
                close(fd);
                return;
            }
        } else {
            if (size != 0 || start != 0) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 3)\n", new_disk_name);
                close(fd);
                return;
            }
        }
    }

    for (int i = 0; i < 126; ++i) {
        Inode *ino = &sb.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int parent = ino->isdir_parent & 0x7F;
        if (parent == 126 || parent == i) {
            fprintf(stderr, "Error: File system in %s is inconsistent (error code: 4)\n", new_disk_name);
            close(fd);
            return;
        }
        if (parent >= 0 && parent <= 125) {
            Inode *p = &sb.inode[parent];
            int pused = (p->isused_size & 0x80) != 0;
            int pisdir = (p->isdir_parent & 0x80) != 0;
            if (!pused || !pisdir) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 4)\n", new_disk_name);
                close(fd);
                return;
            }
        }
    }

    for (int dir = 0; dir < 126; ++dir) {
        Inode *d = &sb.inode[dir];
        int dused = (d->isused_size & 0x80) != 0;
        int disdir = dused && ((d->isdir_parent & 0x80) != 0);
        if (!disdir) continue;
        for (int i = 0; i < 126; ++i) {
            Inode *c1 = &sb.inode[i];
            int c1used = (c1->isused_size & 0x80) != 0;
            if (!c1used) continue;
            int parent1 = c1->isdir_parent & 0x7F;
            if (parent1 != dir) continue;
            for (int j = i+1; j < 126; ++j) {
                Inode *c2 = &sb.inode[j];
                int c2used = (c2->isused_size & 0x80) != 0;
                if (!c2used) continue;
                int parent2 = c2->isdir_parent & 0x7F;
                if (parent2 != dir) continue;
                if (memcmp(c1->name, c2->name, 5) == 0) {
                    fprintf(stderr, "Error: File system in %s is inconsistent (error code: 5)\n", new_disk_name);
                    close(fd);
                    return;
                }
            }
        }
    }

    int allocated[128];
    for (int i = 0; i < 128; ++i) allocated[i] = 0;
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &sb.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int isdir = (ino->isdir_parent & 0x80) != 0;
        if (isdir) continue;
        int size = ino->isused_size & 0x7F;
        int start = ino->start_block;
        for (int b = 0; b < size; ++b) {
            int blk = start + b;
            if (blk < 0 || blk > 127) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 6)\n", new_disk_name);
                close(fd);
                return;
            }
            allocated[blk] += 1;
        }
    }
    allocated[0] += 1; 

    for (int b = 0; b < 128; ++b) {
        int bit = get_bit(sb.free_block_list, b);
        if (bit == 0) {
            if (allocated[b] != 0) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 6)\n", new_disk_name);
                close(fd);
                return;
            }
        } else {
            if (allocated[b] != 1) {
                fprintf(stderr, "Error: File system in %s is inconsistent (error code: 6)\n", new_disk_name);
                close(fd);
                return;
            }
        }
    }

    memcpy(&superblock, &sb, sizeof(Superblock));
    mounted = 1;
    strncpy(mounted_disk, new_disk_name, sizeof(mounted_disk)-1);
    mounted_disk[sizeof(mounted_disk)-1] = '\0';
    disk_fd = fd;
    cwd_inode = 127;
}

void fs_create(char name[5], int size) {
    if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); return; }

    char nname[5] = {0,0,0,0,0};
    for (int i = 0; i < 5 && name[i] != '\0'; ++i) nname[i] = name[i];

    for (int i = 0; i < 126; ++i) {
        Inode *ino = &superblock.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int parent = ino->isdir_parent & 0x7F;
        if (parent != (cwd_inode & 0x7F)) continue;
        if (memcmp(ino->name, nname, 5) == 0) {
            fprintf(stderr, "Error: File or directory %.*s already exists\n", 5, nname);
            return;
        }
    }

    int found_start = -1;
    if (size < 0) { fprintf(stderr, "Error: Cannot allocate %d blocks on disk\n", size); return; }
    if (size > 0) {
        for (int start = 1; start <= 127 - (size - 1); ++start) {
            int ok = 1;
            for (int b = 0; b < size; ++b) {
                int blk = start + b;
                if (get_bit(superblock.free_block_list, blk) != 0) { ok = 0; break; }
            }
            if (ok) { found_start = start; break; }
        }
        if (found_start == -1) {
            fprintf(stderr, "Error: Cannot allocate %d blocks on disk\n", size);
            return;
        }
    }

    int inode_idx = -1;
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &superblock.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) { inode_idx = i; break; }
    }
    if (inode_idx == -1) {
        fprintf(stderr, "Error: Cannot create file %.*s\n", 5, nname);
        return;
    }

    Inode *newi = &superblock.inode[inode_idx];
    memset(newi->name, 0, 5);
    memcpy(newi->name, nname, 5);
    if (size == 0) {
        newi->isused_size = 0x80 | 0x00;
        newi->start_block = 0;
        newi->isdir_parent = 0x80 | (uint8_t)(cwd_inode & 0x7F);
    } else {
        newi->isused_size = 0x80 | (uint8_t)(size & 0x7F);
        newi->start_block = (uint8_t)found_start;
        newi->isdir_parent = (uint8_t)(cwd_inode & 0x7F);

        // Zero out the newly allocated blocks to prevent ghost data
        uint8_t zeros[1024];
        memset(zeros, 0, 1024);
        for (int b = 0; b < size; ++b) {
            set_bit(superblock.free_block_list, found_start + b, 1);
            if (disk_fd >= 0) {
                pwrite_full(disk_fd, zeros, 1024, (off_t)(found_start + b) * 1024);
            }
        }
    }

    if (disk_fd < 0) { fprintf(stderr, "Error: No file system is mounted\n"); return; }
    ssize_t w = pwrite_full(disk_fd, &superblock, sizeof(Superblock), 0);
    if (w != sizeof(Superblock)) {
        fprintf(stderr, "Error: Failed to write superblock to disk\n");
        return;
    }
}

static void delete_inode_recursive(int idx) {
    if (idx < 0 || idx >= 126) return;
    Inode *ino = &superblock.inode[idx];
    int used = (ino->isused_size & 0x80) != 0;
    if (!used) return;
    int isdir = (ino->isdir_parent & 0x80) != 0;
    if (isdir) {
        for (int i = 0; i < 126; ++i) {
            Inode *ch = &superblock.inode[i];
            int cused = (ch->isused_size & 0x80) != 0;
            if (!cused) continue;
            int parent = ch->isdir_parent & 0x7F;
            if (parent == idx) {
                delete_inode_recursive(i);
            }
        }
    } else {
        int size = ino->isused_size & 0x7F;
        int start = ino->start_block;
        for (int b = 0; b < size; ++b) {
            int blk = start + b;
            if (blk >= 0 && blk < 128) {
                set_bit(superblock.free_block_list, blk, 0);
            }
        }
    }
    memset(ino->name, 0, 5);
    ino->isused_size = 0;
    ino->start_block = 0;
    ino->isdir_parent = 0;
}

void fs_delete(char name[5]) {
    if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); return; }

    char nname[5] = {0,0,0,0,0};
    for (int i = 0; i < 5 && name[i] != '\0'; ++i) nname[i] = name[i];

    int found = -1;
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &superblock.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int parent = ino->isdir_parent & 0x7F;
        if (parent != (cwd_inode & 0x7F)) continue;
        if (memcmp(ino->name, nname, 5) == 0) { found = i; break; }
    }
    if (found == -1) {
        fprintf(stderr, "Error: File or directory %.*s does not exist\n", 5, nname);
        return;
    }

    delete_inode_recursive(found);

    if (disk_fd < 0) { fprintf(stderr, "Error: No file system is mounted\n"); return; }
    ssize_t w = pwrite_full(disk_fd, &superblock, sizeof(Superblock), 0);
    if (w != sizeof(Superblock)) {
        fprintf(stderr, "Error: Failed to write superblock to disk\n");
        return;
    }
}

void fs_read(char name[5], int block_num) {
    if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); return; }

    char nname[5] = {0,0,0,0,0};
    for (int i = 0; i < 5 && name[i] != '\0'; ++i) nname[i] = name[i];

    Inode *target = NULL;
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &superblock.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int parent = ino->isdir_parent & 0x7F;
        if (parent != (cwd_inode & 0x7F)) continue;
        if (memcmp(ino->name, nname, 5) == 0) { target = ino; break; }
    }
    if (!target) {
        fprintf(stderr, "Error: File %.*s does not exist\n", 5, nname);
        return;
    }

    int isdir = (target->isdir_parent & 0x80) != 0;
    if (isdir) {
        fprintf(stderr, "Error: File %.*s does not exist\n", 5, nname);
        return;
    }

    int size = target->isused_size & 0x7F;
    if (block_num < 0 || block_num >= size) {
        fprintf(stderr, "Error: %.*s does not have block %d\n", 5, nname, block_num);
        return;
    }

    int phys = target->start_block + block_num;
    off_t offset = (off_t)phys * 1024;
    if (disk_fd < 0) { fprintf(stderr, "Error: No file system is mounted\n"); return; }
    ssize_t r = pread_full(disk_fd, buffer1024, 1024, offset);
    if (r != 1024) {
        fprintf(stderr, "Error: Failed to read block from disk\n");
        return;
    }
}

void fs_write(char name[5], int block_num) {
    if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); return; }

    char nname[5] = {0,0,0,0,0};
    for (int i = 0; i < 5 && name[i] != '\0'; ++i) nname[i] = name[i];

    Inode *target = NULL;
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &superblock.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int parent = ino->isdir_parent & 0x7F;
        if (parent != (cwd_inode & 0x7F)) continue;
        if (memcmp(ino->name, nname, 5) == 0) { target = ino; break; }
    }
    if (!target) {
        fprintf(stderr, "Error: File %.*s does not exist\n", 5, nname);
        return;
    }

    int isdir = (target->isdir_parent & 0x80) != 0;
    if (isdir) {
        fprintf(stderr, "Error: File %.*s does not exist\n", 5, nname);
        return;
    }

    int size = target->isused_size & 0x7F;
    if (block_num < 0 || block_num >= size) {
        fprintf(stderr, "Error: %.*s does not have block %d\n", 5, nname, block_num);
        return;
    }

    int phys = target->start_block + block_num;
    off_t offset = (off_t)phys * 1024;
    if (disk_fd < 0) { fprintf(stderr, "Error: No file system is mounted\n"); return; }
    ssize_t w = pwrite_full(disk_fd, buffer1024, 1024, offset);
    if (w != 1024) {
        fprintf(stderr, "Error: Failed to write block to disk\n");
        return;
    }
}

void fs_buff(uint8_t buff[1024]) {
    if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); return; }
    memcpy(buffer1024, buff, 1024);
}

void fs_ls(void) {
    if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); return; }

    int children[126]; int nc = 0;
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &superblock.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int parent = ino->isdir_parent & 0x7F;
        if (parent == (cwd_inode & 0x7F)) {
            children[nc++] = i;
        }
    }

    int count_current = nc + 2; 

    int parent_idx;
    if (cwd_inode == 127) parent_idx = 127; 
    else parent_idx = superblock.inode[cwd_inode].isdir_parent & 0x7F;
    int parent_children = 0;
    if (parent_idx == 127) {
        for (int i = 0; i < 126; ++i) {
            Inode *ino = &superblock.inode[i];
            int used = (ino->isused_size & 0x80) != 0;
            if (!used) continue;
            int parent = ino->isdir_parent & 0x7F;
            if (parent == 127) parent_children++;
        }
    } else {
        for (int i = 0; i < 126; ++i) {
            Inode *ino = &superblock.inode[i];
            int used = (ino->isused_size & 0x80) != 0;
            if (!used) continue;
            int parent = ino->isdir_parent & 0x7F;
            if (parent == parent_idx) parent_children++;
        }
    }
    int count_parent = parent_children + 2;

    printf("%-7s %d\n", ".", count_current);
    printf("%-7s %d\n", "..", count_parent);

    for (int ci = 0; ci < nc; ++ci) {
        Inode *ino = &superblock.inode[children[ci]];
        char name[6]; memcpy(name, ino->name, 5); name[5] = '\0';
        int isdir = (ino->isdir_parent & 0x80) != 0;
        if (isdir) {
            int cnt = 0;
            int diridx = children[ci];
            for (int j = 0; j < 126; ++j) {
                Inode *c = &superblock.inode[j];
                int used = (c->isused_size & 0x80) != 0;
                if (!used) continue;
                int parent = c->isdir_parent & 0x7F;
                if (parent == diridx) cnt++;
            }
            printf("%-7s %d\n", name, cnt + 2);
        } else {
            int sz = ino->isused_size & 0x7F;
            // CHANGE: Width 6 for files to match expected output spacing
            printf("%-6s %2d KB\n", name, sz);
        }
    }
}

void fs_defrag(void) {
    if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); return; }
    if (disk_fd < 0) { fprintf(stderr, "Error: No file system is mounted\n"); return; }

    struct FileData {
        int inode_idx;
        int size;
        uint8_t *data;
    } files[126];
    int file_count = 0;

    // 1. Read all file data into memory
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &superblock.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int isdir = (ino->isdir_parent & 0x80) != 0;
        if (isdir) continue; // directories have no data blocks
        
        int size = ino->isused_size & 0x7F;
        if (size > 0) {
            files[file_count].inode_idx = i;
            files[file_count].size = size;
            files[file_count].data = malloc(size * 1024);
            if (!files[file_count].data) {
                fprintf(stderr, "Error: Malloc failed during defrag\n");
                for(int k=0; k<file_count; k++) free(files[k].data);
                return;
            }
            off_t offset = (off_t)ino->start_block * 1024;
            ssize_t r = pread_full(disk_fd, files[file_count].data, size * 1024, offset);
            if (r != size * 1024) {
                fprintf(stderr, "Error: Failed to read file data during defrag\n");
                for(int k=0; k<=file_count; k++) free(files[k].data);
                return;
            }
            file_count++;
        }
    }

    // 2. Prepare new bitmap and write pointer
    uint8_t new_bitmap[16];
    memset(new_bitmap, 0, 16);
    set_bit(new_bitmap, 0, 1); // Superblock is used
    int current_block = 1;

    // 3. Write data back contiguously
    for (int k = 0; k < file_count; ++k) {
        int idx = files[k].inode_idx;
        int size = files[k].size;
        
        superblock.inode[idx].start_block = (uint8_t)current_block;
        
        off_t offset = (off_t)current_block * 1024;
        ssize_t w = pwrite_full(disk_fd, files[k].data, size * 1024, offset);
        if (w != size * 1024) {
            fprintf(stderr, "Error: Failed to write data during defrag\n");
            for(int j=0; j<file_count; j++) free(files[j].data);
            return;
        }

        for (int b = 0; b < size; ++b) {
            set_bit(new_bitmap, current_block + b, 1);
        }

        current_block += size;
        free(files[k].data);
    }

    // 4. Zero out remaining blocks to clean "ghost" data
    uint8_t zeros[1024];
    memset(zeros, 0, 1024);
    for (int b = current_block; b < 128; ++b) {
        pwrite_full(disk_fd, zeros, 1024, (off_t)b * 1024);
    }

    // 5. Update superblock free list and persist
    memcpy(superblock.free_block_list, new_bitmap, sizeof(new_bitmap));
    ssize_t w = pwrite_full(disk_fd, &superblock, sizeof(Superblock), 0);
    if (w != sizeof(Superblock)) {
        fprintf(stderr, "Error: Failed to write superblock after defrag\n");
    }
}

void fs_cd(char name[5]) {
    if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); return; }

    char nname[6] = {0,0,0,0,0,0};
    for (int i = 0; i < 5 && name[i] != '\0'; ++i) nname[i] = name[i];

    if (strcmp(nname, ".") == 0) return;
    if (strcmp(nname, "..") == 0) {
        if (cwd_inode == 127) return; 
        Inode *cur = &superblock.inode[cwd_inode];
        int parent = cur->isdir_parent & 0x7F;
        cwd_inode = parent;
        return;
    }

    int found = -1;
    for (int i = 0; i < 126; ++i) {
        Inode *ino = &superblock.inode[i];
        int used = (ino->isused_size & 0x80) != 0;
        if (!used) continue;
        int parent = ino->isdir_parent & 0x7F;
        if (parent != (cwd_inode & 0x7F)) continue;
        if (memcmp(ino->name, nname, 5) == 0) { found = i; break; }
    }
    if (found == -1) {
        fprintf(stderr, "Error: Directory %.*s does not exist\n", 5, nname);
        return;
    }

    Inode *dest = &superblock.inode[found];
    int isdir = (dest->isdir_parent & 0x80) != 0;
    if (!isdir) {
        fprintf(stderr, "Error: Directory %.*s does not exist\n", 5, nname);
        return;
    }

    cwd_inode = found;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <input_file>\n", argv[0]);
        return 1;
    }
    memset(buffer1024, 0, sizeof(buffer1024));

    const char *input_name = argv[1];
    const char *slash = strrchr(argv[1], '/');
    if (slash) input_name = slash + 1;

    FILE *f = fopen(argv[1], "r");
    if (!f) {
        fprintf(stderr, "Cannot open input file %s\n", argv[1]);
        return 1;
    }
    char *line = NULL;
    size_t len = 0;
    ssize_t read;
    int lineno = 0;
    while ((read = getline(&line, &len, f)) != -1) {
        lineno++;
        while (read > 0 && (line[read-1] == '\n' || line[read-1] == '\r')) { line[--read] = '\0'; }
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0') continue;
        char cmd;
        char arg1[256] = {0};
        char arg2[256] = {0};
        if (sscanf(p, "%c", &cmd) != 1) {
            fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno);
            continue;
        }
        if (cmd == 'M') {
            int matched = sscanf(p, "M %255s", arg1);
            if (matched != 1) {
                fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno);
                continue;
            }
            fs_mount(arg1);
            continue;
        } else if (cmd == 'C') {
            int matched = sscanf(p, "C %255s %255s", arg1, arg2);
            char extra[2];
            if (matched != 2 || sscanf(p, "C %255s %255s %1s", arg1, arg2, extra) == 3) {
                fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno);
                continue;
            }
            if ((int)strlen(arg1) > 5) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            char *endp; long sz = strtol(arg2, &endp, 10);
            if (*endp != '\0' || sz < 0 || sz > 127) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); continue; }
            fs_create(arg1, (int)sz);
            continue;
        } else if (cmd == 'D') {
            int matched = sscanf(p, "D %255s", arg1);
            char extra[2];
            if (matched != 1 || sscanf(p, "D %255s %1s", arg1, extra) == 2) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if ((int)strlen(arg1) > 5) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); continue; }
            fs_delete(arg1);
            continue;
        } else if (cmd == 'R') {
            int matched = sscanf(p, "R %255s %255s", arg1, arg2);
            char extra[2];
            if (matched != 2 || sscanf(p, "R %255s %255s %1s", arg1, arg2, extra) == 3) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if ((int)strlen(arg1) > 5) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            char *endp; long bn = strtol(arg2, &endp, 10);
            if (*endp != '\0' || bn < 0) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); continue; }
            fs_read(arg1, (int)bn);
            continue;
        } else if (cmd == 'W') {
            int matched = sscanf(p, "W %255s %255s", arg1, arg2);
            char extra[2];
            if (matched != 2 || sscanf(p, "W %255s %255s %1s", arg1, arg2, extra) == 3) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if ((int)strlen(arg1) > 5) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            char *endp; long bn = strtol(arg2, &endp, 10);
            if (*endp != '\0' || bn < 0) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); continue; }
            fs_write(arg1, (int)bn);
            continue;
        } else if (cmd == 'B') {
            const char *q = p + 1;
            while (*q == ' ' || *q == '\t') ++q;
            size_t slen = strlen(q);
            if (slen == 0 || slen > 1024) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); continue; }
            uint8_t tmpbuf[1024];
            memset(tmpbuf, 0, 1024);
            memcpy(tmpbuf, q, slen);
            fs_buff(tmpbuf);
            continue;
        } else if (cmd == 'L') {
            char extra[2]; if (sscanf(p, "L %1s", extra) == 1) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); continue; }
            fs_ls();
            continue;
        } else if (cmd == 'O') {
            char extra[2]; if (sscanf(p, "O %1s", extra) == 1) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); continue; }
            fs_defrag();
            continue;
        } else if (cmd == 'Y') {
            int matched = sscanf(p, "Y %255s", arg1);
            char extra[2];
            if (matched != 1 || sscanf(p, "Y %255s %1s", arg1, extra) == 2) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if ((int)strlen(arg1) > 5) { fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno); continue; }
            if (!mounted) { fprintf(stderr, "Error: No file system is mounted\n"); continue; }
            fs_cd(arg1);
            continue;
        } else {
            fprintf(stderr, "Command Error: %s, %d\n", input_name, lineno);
            continue;
        }
    }

    free(line);
    fclose(f);
    if (disk_fd >= 0) close(disk_fd);
    return 0;
}