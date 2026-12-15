/* Host test for the ext2/3/4 driver and the ext4-lite formatter.
 *
 * The test image is created by the in-tree formatter, so it needs no mke2fs.
 * It exercises mount, read/write, directory growth, rename, unlink, rmdir
 * and a remount.  The write paths are checked against the same on-disk
 * structures e2fsck validates (the development loop also runs e2fsck -fn on
 * generated images; see AGENTS.md).
 *
 * Build/run with `make test-ext`.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ext.c"
#include "extformat.c"

static unsigned char *test_disk;
static unsigned int test_sectors;
static blk_dev_t test_dev;

int blk_read(blk_dev_t *d, unsigned int lba, void *buf, unsigned int count)
{
	(void)d;
	if ((unsigned long long)lba + count > test_sectors)
		return -1;
	memcpy(buf, test_disk + (size_t)lba * 512, (size_t)count * 512);
	return 0;
}

int blk_write(blk_dev_t *d, unsigned int lba, const void *buf,
	      unsigned int count)
{
	(void)d;
	if ((unsigned long long)lba + count > test_sectors)
		return -1;
	memcpy(test_disk + (size_t)lba * 512, buf, (size_t)count * 512);
	return 0;
}

int blk_flush(blk_dev_t *d)
{
	(void)d;
	return 0;
}

unsigned int mm_alloc_page(void)
{
	return (unsigned int)calloc(1, 4096);
}

unsigned int mm_alloc_pages(unsigned int n)
{
	return (unsigned int)calloc(n, 4096);
}

unsigned int mm_free_pages(void)
{
	return 0;
}

void mm_free_page(unsigned int addr)
{
	(void)addr;
}

void *kmalloc(unsigned int n)
{
	return calloc(1, n);
}

void kfree(void *p)
{
	free(p);
}

void serial_putc(unsigned int port, char c)
{
	(void)port;
	putchar(c);
}

void serial_puts(unsigned int port, const char *s)
{
	(void)port;
	fputs(s, stdout);
}

void serial_puthex(unsigned int port, unsigned int n)
{
	(void)port;
	printf("%x", n);
}

void serial_putdec(unsigned int port, unsigned int n)
{
	(void)port;
	printf("%u", n);
}

void io_putstr(const char *s)
{
	fputs(s, stdout);
}

void format_putdec(unsigned int v)
{
	printf("%u", v);
}

void vfs_mount_changed(struct vfs_mount *m)
{
	(void)m;
}

void bkl_lock(void)
{
}

void bkl_unlock(void)
{
}

void process_sleep_ms(unsigned int ms)
{
	(void)ms;
}

static int fails;

static void check(int ok, const char *what)
{
	if (!ok) {
		printf("FAIL: %s\n", what);
		fails++;
	}
}

static int write_str(struct vfs_mount *m, const char *path, const char *s)
{
	return ext_ops.write_file(m, path, s, (unsigned int)strlen(s));
}

int main(void)
{
	struct ext_fs fs;
	struct vfs_mount m;
	char buf[256];
	int r;

	test_sectors = 65536;           /* 32 MB, four groups */
	test_disk = calloc(1, (size_t)test_sectors * 512);
	memset(&test_dev, 0, sizeof(test_dev));
	test_dev.name = "test0";
	test_dev.kind = BLK_SATA;
	test_dev.present = 1;
	test_dev.total_sectors = test_sectors;

	r = ext_format_partition(&test_dev, 0, test_sectors);
	check(r == 0, "format ext4-lite");
	if (r != 0)
		return 1;
	r = ext_mount(&test_dev, 0, &fs);
	check(r == 0 && ext_is_writable(&fs), "mount writable");
	if (r != 0)
		return 1;
	memset(&m, 0, sizeof(m));
	m.ext = &fs;

	check(write_str(&m, "hello.txt", "hello world\n") == 0, "create");
	r = ext_ops.read_file(&m, "hello.txt", buf, sizeof(buf) - 1);
	check(r == 12 && !memcmp(buf, "hello world\n", 12), "read back");

	/* Group 1 starts INODE_UNINIT | BLOCK_UNINIT.  Force both allocators
	 * there so the driver has to build the inode table, inode bitmap and
	 * block bitmap. */
	{
		unsigned char *lazy = malloc(64 * 1024);

		memset(lazy, 0x6B, 64 * 1024);
		fs.inode_group_hint = 1;
		fs.alloc_group_hint = 1;
		check(ext_ops.write_file(&m, "lazy.bin", lazy,
					 64 * 1024) == 0,
		      "lazy group write");
		r = ext_ops.read_file(&m, "lazy.bin", lazy, 64 * 1024);
		check(r == 64 * 1024, "lazy group read size");
		check(lazy[0] == 0x6B && lazy[60000] == 0x6B,
		      "lazy group read data");
		check(ext_ops.unlink(&m, "lazy.bin") == 0,
		      "lazy group unlink");
		fs.inode_group_hint = 0;
		fs.alloc_group_hint = 0;
		free(lazy);
	}

	{
		char longpath[220];

		memset(longpath, 'L', 200);
		longpath[200] = '\0';
		check(write_str(&m, longpath, "long\n") == 0, "long name create");
		r = ext_ops.read_file(&m, longpath, buf, sizeof(buf) - 1);
		check(r == 5 && !memcmp(buf, "long\n", 5), "long name read");
		check(ext_ops.unlink(&m, longpath) == 0, "long name unlink");
	}

	check(ext_ops.mkdir(&m, "dir") == 0, "mkdir");
	check(write_str(&m, "dir/a.txt", "alpha\n") == 0, "write nested");
	check(ext_ops.rename(&m, "dir/a.txt", "dir/b.txt") == 0, "rename");
	r = ext_ops.read_file(&m, "dir/b.txt", buf, sizeof(buf) - 1);
	check(r == 6 && !memcmp(buf, "alpha\n", 6), "read renamed");
	check(ext_ops.rename(&m, "dir/b.txt", "moved.txt") == 0, "move");
	check(ext_ops.unlink(&m, "moved.txt") == 0, "unlink");
	check(ext_ops.rmdir(&m, "dir") == 0, "rmdir");

	/* Grow a directory past one block. */
	check(ext_ops.mkdir(&m, "many") == 0, "mkdir many");
	{
		unsigned int i;

		for (i = 0; i < 60; i++) {
			char p[32];

			sprintf(p, "many/f%02u", i);
			if (write_str(&m, p, "x") != 0) {
				printf("FAIL: write %s\n", p);
				fails++;
				break;
			}
		}
	}
	{
		unsigned int i, n = 0;
		struct vfs_dirent d;

		for (i = 0; ; i++) {
			r = ext_ops.list_dir(&m, "many", i, &d);
			if (r == 0)
				break;
			if (r < 0) {
				printf("FAIL: list many\n");
				fails++;
				break;
			}
			n++;
		}
		check(n == 60, "directory growth listing");
	}
	for (unsigned int i = 0; i < 60; i++) {
		char p[32];

		sprintf(p, "many/f%02u", i);
		check(ext_ops.unlink(&m, p) == 0, "unlink many");
	}
	check(ext_ops.rmdir(&m, "many") == 0, "rmdir many");

	/* A larger file exercises the block-map path / indirect blocks. */
	{
		unsigned char *big = malloc(256 * 1024);

		memset(big, 0x5A, 256 * 1024);
		check(ext_ops.write_file(&m, "big.bin", big, 256 * 1024) == 0,
		      "write big");
		r = ext_ops.read_file(&m, "big.bin", big, 256 * 1024);
		check(r == 256 * 1024, "read big size");
		check(big[0] == 0x5A && big[200000] == 0x5A, "read big data");
		free(big);
		check(ext_ops.unlink(&m, "big.bin") == 0, "unlink big");
	}

	/* fd API: partial writes, holes, truncate and extent conversion. */
	{
		struct vfs_handle h, h2;
		unsigned char tmp[4096];
		unsigned char *blk = malloc(8192);
		unsigned int k;

		memset(&h, 0, sizeof(h));
		memset(&h2, 0, sizeof(h2));
		check(ext_ops.open(&m, "h.bin", SYS_O_CREAT | SYS_O_RDWR,
				   &h) == 0, "fd create");
		memset(&h2, 0, sizeof(h2));
		check(ext_ops.open(&m, "h.bin", SYS_O_CREAT | SYS_O_EXCL,
				   &h2) == VFS_EEXIST, "fd excl");
		memset(&h2, 0, sizeof(h2));
		check(ext_ops.open(&m, "h.bin", SYS_O_RDWR, &h2) == 0,
		      "fd open second");
		check(ext_ops.write(&m, &h, 0, "hello", 5) == 5,
		      "fd write head");
		check(ext_ops.write(&m, &h, 10, "world", 5) == 5,
		      "fd write past eof");
		memset(tmp, 0, 32);
		check(ext_ops.read(&m, &h, 0, tmp, 32) == 15,
		      "fd read size");
		check(!memcmp(tmp, "hello\0\0\0\0\0world", 15),
		      "fd zero gap");
		memset(blk, 0, 8192);
		for (k = 0; k < 8192; k++)
			blk[k] = (unsigned char)(k * 3 + 7);
		check(ext_ops.write(&m, &h, 4090, blk, 20) == 20,
		      "fd write across blocks");
		check(ext_ops.truncate(&m, &h, 4100) == 0,
		      "fd truncate shrink");
		memset(tmp, 0xEE, sizeof(tmp));
		check(ext_ops.read(&m, &h, 4090, tmp, 10) == 10 &&
		      tmp[0] == blk[0] && tmp[9] == blk[9],
		      "fd read after shrink");
		check(ext_ops.truncate(&m, &h, 4200) == 0,
		      "fd truncate grow");
		memset(tmp, 0xEE, 128);
		check(ext_ops.read(&m, &h, 4100, tmp, 100) == 100,
		      "fd read grown");
		for (k = 0; k < 100; k++)
			if (tmp[k]) break;
		check(k == 100, "fd truncate grow zeros");
		check(ext_ops.fstat(&m, &h2, &k, 0) == 0 && k == 4200,
		      "fd fstat sees size");
		check(ext_ops.write(&m, &h2, 1, "E", 1) == 1,
		      "fd second handle write");
		memset(tmp, 0, 8);
		check(ext_ops.read(&m, &h, 0, tmp, 5) == 5 &&
		      !memcmp(tmp, "hEllo", 5), "fd coherence");
		check(ext_ops.truncate(&m, &h, 0) == 0,
		      "fd truncate zero");

		/* Start with a whole-file write (extent-mapped inode), then
		 * partially overwrite and extend it through the fd path. */
		for (k = 0; k < 8192; k++)
			blk[k] = (unsigned char)(k ^ 0x5A);
		check(ext_ops.write_file(&m, "conv.bin", blk, 8192) == 0,
		      "conv write whole");
		memset(&h, 0, sizeof(h));
		check(ext_ops.open(&m, "conv.bin", SYS_O_RDWR, &h) == 0,
		      "conv open");
		check(ext_ops.write(&m, &h, 100, "XYZ", 3) == 3,
		      "conv overwrite extent file");
		check(ext_ops.write(&m, &h, 9000, "END", 3) == 3,
		      "conv extend extent file");
		memset(blk, 0, 8192);
		check(ext_ops.read(&m, &h, 0, blk, 8192) == 8192,
		      "conv read back");
		check(blk[100] == 'X' && blk[102] == 'Z' &&
		      blk[99] == (unsigned char)(99 ^ 0x5A) &&
		      blk[103] == (unsigned char)(103 ^ 0x5A),
		      "conv overwrite data");
		memset(blk, 0xEE, 4096);
		check(ext_ops.read(&m, &h, 8192, blk, 808) == 808,
		      "conv read gap");
		for (k = 0; k < 808; k++)
			if (blk[k]) break;
		check(k == 808, "conv gap zeros");
		check(ext_ops.read(&m, &h, 9000, tmp, 3) == 3 &&
		      !memcmp(tmp, "END", 3), "conv tail data");
		check(ext_ops.fstat(&m, &h, &k, 0) == 0 && k == 9003,
		      "conv size");
		check(ext_ops.unlink(&m, "conv.bin") == 0, "conv unlink");
		free(blk);
	}

	/* Remount and read the persisted file. */
	r = ext_mount(&test_dev, 0, &fs);
	check(r == 0, "remount");
	memset(&m, 0, sizeof(m));
	m.ext = &fs;
	r = ext_ops.read_file(&m, "hello.txt", buf, sizeof(buf) - 1);
	check(r == 12 && !memcmp(buf, "hello world\n", 12), "read after remount");

	printf(fails ? "ext_test: FAILED (%d)\n" : "ext_test: ok\n", fails);
	return fails ? 1 : 0;
}
