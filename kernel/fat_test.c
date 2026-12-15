/* Host test for the FAT driver: VFAT long-name read/write, short aliases,
 * directory growth, rename/move, delete and remount.  The test formats its
 * own FAT images with the in-tree formatter.
 *
 * Build/run with `make test-fat`.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fat.c"
#include "fatformat.c"

static unsigned char *test_disk;
static unsigned int test_sectors;
static blk_dev_t test_dev;
static int fails;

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

unsigned int mm_alloc_pages(unsigned int n)
{
	return (unsigned int)calloc(n, 4096);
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

void io_putchar(char c)
{
	putchar(c);
}

void io_putstr(const char *s)
{
	fputs(s, stdout);
}

void bkl_lock(void)
{
}

void bkl_unlock(void)
{
}

void bkl_pause(void)
{
}

void bkl_resume(void)
{
}

void process_sleep_ms(unsigned int ms)
{
	(void)ms;
}

int tzconf_local_now(struct sys_local_time *out)
{
	memset(out, 0, sizeof(*out));
	out->dt.year = 2026;
	out->dt.month = 12;
	out->dt.day = 15;
	out->dt.hour = 12;
	out->dt.minute = 0;
	out->dt.second = 0;
	return 0;
}

static void check(int ok, const char *what)
{
	if (!ok) {
		printf("FAIL: %s\n", what);
		fails++;
	}
}

static int write_path(fat_fs_t *fs, const char *path, const void *data,
		      unsigned int len)
{
	unsigned int dir;
	char name[FAT_NAME_MAX + 1];
	int r = fat_resolve_path(fs, path, &dir, name);

	if (r != 0)
		return r;
	return fat_write_file_in(fs, dir, name, data, len);
}

static int write_str(fat_fs_t *fs, const char *path, const char *s)
{
	return write_path(fs, path, s, (unsigned int)strlen(s));
}

static int read_path(fat_fs_t *fs, const char *path, void *buf,
		     unsigned int max)
{
	unsigned int dir;
	char name[FAT_NAME_MAX + 1];
	int r = fat_resolve_path(fs, path, &dir, name);

	if (r != 0)
		return r;
	return fat_read_file_in(fs, dir, name, buf, max);
}

static int unlink_path(fat_fs_t *fs, const char *path)
{
	unsigned int dir;
	char name[FAT_NAME_MAX + 1];
	int r = fat_resolve_path(fs, path, &dir, name);

	if (r != 0)
		return r;
	return fat_delete_file_in(fs, dir, name);
}

static int mkdir_path(fat_fs_t *fs, const char *path)
{
	unsigned int dir;
	char name[FAT_NAME_MAX + 1];
	int r = fat_resolve_path(fs, path, &dir, name);

	if (r != 0)
		return r;
	return fat_mkdir(fs, dir, name);
}

static int rmdir_path(fat_fs_t *fs, const char *path)
{
	unsigned int dir;
	char name[FAT_NAME_MAX + 1];
	int r = fat_resolve_path(fs, path, &dir, name);

	if (r != 0)
		return r;
	return fat_rmdir(fs, dir, name);
}

struct list_check {
	int count;
	int long_seen;
	int short_seen;
	int found_long;
};

static struct list_check *list_ctx_current;

static void list_cb_check(const char *name, int is_dir, unsigned int size,
			  int lfn)
{
	struct list_check *c = list_ctx_current;

	(void)is_dir;
	(void)size;
	if (lfn)
		c->long_seen++;
	else
		c->short_seen++;
	c->count++;
	if (lfn && strcmp(name, "LongFileNameTwo.txt") == 0)
		c->found_long++;
}

static void mini_suite(fat_fs_t *fs)
{
	char buf[128];
	int r;

	check(write_str(fs, "Second Long File Name.txt", "second\n") == 0,
	      "mini create long");
	r = read_path(fs, "second long file name.txt", buf, sizeof(buf) - 1);
	check(r == 7 && !memcmp(buf, "second\n", 7), "mini read long");
	check(mkdir_path(fs, "A Long Directory") == 0, "mini mkdir long");
	check(write_str(fs, "A Long Directory/nested file.txt", "nested\n") == 0,
	      "mini write nested");
	r = read_path(fs, "A Long Directory/nested file.txt", buf,
		      sizeof(buf) - 1);
	check(r == 7 && !memcmp(buf, "nested\n", 7), "mini read nested");
	check(fat_rename(fs, "A Long Directory/nested file.txt",
			 "A Long Directory/renamed nested.txt") == 0,
	      "mini rename nested");
	r = read_path(fs, "A Long Directory/renamed nested.txt", buf,
		      sizeof(buf) - 1);
	check(r == 7 && !memcmp(buf, "nested\n", 7), "mini read renamed");
	check(unlink_path(fs, "A Long Directory/renamed nested.txt") == 0,
	      "mini unlink nested");
	check(rmdir_path(fs, "A Long Directory") == 0, "mini rmdir long");
	check(unlink_path(fs, "second~1.txt") == 0,
	      "mini unlink long via short alias");
}

static void build_fat32_image(void)
{
	unsigned int total = 70000, reserved = 32, spc = 1;
	unsigned int fat_sectors, data_start;
	unsigned char *sec;

	memset(test_disk, 0, (size_t)test_sectors * 512);
	fat_sectors = ((total + 2u) * 4u + 511u) / 512u;
	data_start = reserved + 2u * fat_sectors;
	sec = test_disk;
	sec[0x0B] = 0x00; sec[0x0C] = 0x02;   /* 512 */
	sec[0x0D] = (unsigned char)spc;
	sec[0x0E] = (unsigned char)reserved; sec[0x0F] = (unsigned char)(reserved >> 8);
	sec[0x10] = 2;
	sec[0x13] = 0; sec[0x14] = 0;
	sec[0x15] = 0xF8;
	sec[0x16] = 0; sec[0x17] = 0;
	sec[0x20] = (unsigned char)total;
	sec[0x21] = (unsigned char)(total >> 8);
	sec[0x22] = (unsigned char)(total >> 16);
	sec[0x23] = (unsigned char)(total >> 24);
	sec[0x24] = (unsigned char)fat_sectors;
	sec[0x25] = (unsigned char)(fat_sectors >> 8);
	sec[0x26] = (unsigned char)(fat_sectors >> 16);
	sec[0x27] = (unsigned char)(fat_sectors >> 24);
	sec[0x2C] = 2; sec[0x2D] = 0; sec[0x2E] = 0; sec[0x2F] = 0;
	memcpy(sec + 0x47, "NEBOSDATA  ", 11);
	sec[510] = 0x55;
	sec[511] = 0xAA;
	{
		unsigned int f, off;
		unsigned char e[12] = {
			0xF8, 0xFF, 0xFF, 0x0F,
			0xFF, 0xFF, 0xFF, 0x0F,
			0xFF, 0xFF, 0xFF, 0x0F
		};

		for (f = 0; f < 2; f++) {
			off = (reserved + f * fat_sectors) * 512;
			memcpy(test_disk + off, e, sizeof(e));
		}
	}
	(void)data_start;
}

int main(void)
{
	fat_fs_t fs;
	unsigned int type = 0;
	char buf[512];
	int r, i;

	test_sectors = 2048 + 131072;   /* 64 MiB partition, FAT16, 2 KiB clusters */
	test_disk = calloc(1, (size_t)test_sectors * 512);
	memset(&test_dev, 0, sizeof(test_dev));
	test_dev.name = "test0";
	test_dev.kind = BLK_SATA;
	test_dev.present = 1;
	test_dev.total_sectors = test_sectors;

	r = fat_format_partition(&test_dev, 2048, 131072, "NEBOSDATA", &type);
	check(r == 0 && type == 16, "format FAT16");
	if (r != 0)
		return 1;
	r = fat_mount(&test_dev, 2048, &fs);
	check(r == 0, "mount FAT16");
	if (r != 0)
		return 1;
	/* Long file names, mixed case and short-only names. */
	check(write_str(&fs, "hello long name.txt", "hello world\n") == 0,
	      "create long name");
	r = read_path(&fs, "hello long name.txt", buf, sizeof(buf) - 1);
	check(r == 12 && !memcmp(buf, "hello world\n", 12), "read long name");
	check(read_path(&fs, "HELLO LONG NAME.TXT", buf, sizeof(buf) - 1) == 12,
	      "read long name case-insensitive");
	check(write_str(&fs, "MyFile.Txt", "mixed\n") == 0, "create mixed case");
	r = read_path(&fs, "myfile.txt", buf, sizeof(buf) - 1);
	check(r == 6 && !memcmp(buf, "mixed\n", 6), "read mixed case folded");
	r = read_path(&fs, "MYFILE.TXT", buf, sizeof(buf) - 1);
	check(r == 6 && !memcmp(buf, "mixed\n", 6), "read mixed via short");
	check(write_str(&fs, "PLAIN.TXT", "short\n") == 0, "create short-only");
	r = read_path(&fs, "plain.txt", buf, sizeof(buf) - 1);
	check(r == 6 && !memcmp(buf, "short\n", 6), "read short-only");

	/* Alias collision: two long names with the same leading base. */
	check(write_str(&fs, "LongFileNameOne.txt", "one\n") == 0,
	      "create long 1");
	check(write_str(&fs, "LongFileNameTwo.txt", "two\n") == 0,
	      "create long 2");
	r = read_path(&fs, "LongFileNameOne.txt", buf, sizeof(buf) - 1);
	check(r == 4 && !memcmp(buf, "one\n", 4), "read long 1");
	r = read_path(&fs, "LongFileNameTwo.txt", buf, sizeof(buf) - 1);
	check(r == 4 && !memcmp(buf, "two\n", 4), "read long 2");
	check(unlink_path(&fs, "longfi~1.txt") == 0,
	      "unlink long file via short alias");
	check(fat_stat(&fs, "LongFileNameOne.txt", 0, 0) != 0,
	      "short-alias unlink removed long entry");

	/* 255-character name / many LFN entries. */
	{
		char longname[256];

		memset(longname, 'n', 251);
		memcpy(longname + 251, ".txt", 5);
		longname[255] = '\0';
		check(write_str(&fs, longname, "max\n") == 0,
		      "create 255-char name");
		r = read_path(&fs, longname, buf, sizeof(buf) - 1);
		check(r == 4 && !memcmp(buf, "max\n", 4),
		      "read 255-char name");
		check(unlink_path(&fs, longname) == 0, "unlink 255-char name");
	}

	/* UTF-8 long name. */
	check(write_str(&fs, "caf\xc3\xa9 menu.txt", "coffee\n") == 0,
	      "create UTF-8 name");
	r = read_path(&fs, "caf\xc3\xa9 menu.txt", buf, sizeof(buf) - 1);
	check(r == 7 && !memcmp(buf, "coffee\n", 7), "read UTF-8 name");

	/* Directories, nested long names, rename and move. */
	check(mkdir_path(&fs, "My Documents") == 0, "mkdir long");
	check(write_str(&fs, "My Documents/quarterly report 2026.txt",
			"report\n") == 0, "write nested long");
	r = read_path(&fs, "My Documents/quarterly report 2026.txt", buf,
		      sizeof(buf) - 1);
	check(r == 7 && !memcmp(buf, "report\n", 7), "read nested long");
	check(fat_rename(&fs, "My Documents/quarterly report 2026.txt",
			 "My Documents/final report.txt") == 0,
	      "rename long in dir");
	r = read_path(&fs, "My Documents/final report.txt", buf,
		      sizeof(buf) - 1);
	check(r == 7 && !memcmp(buf, "report\n", 7), "read renamed long");
	check(fat_rename(&fs, "My Documents/final report.txt",
			 "moved report.txt") == 0, "move long out");
	check(read_path(&fs, "moved report.txt", buf, sizeof(buf) - 1) == 7,
	      "read moved long");
	check(fat_rename(&fs, "My Documents", "Archive 2026") == 0,
	      "rename directory");
	check(mkdir_path(&fs, "Archive 2026/sub folder") == 0,
	      "mkdir nested long");
	check(write_str(&fs, "Archive 2026/sub folder/x y z.txt", "xyz\n") == 0,
	      "write nested 2");
	check(unlink_path(&fs, "Archive 2026/sub folder/x y z.txt") == 0,
	      "unlink nested 2");
	check(rmdir_path(&fs, "Archive 2026/sub folder") == 0,
	      "rmdir nested long");
	check(rmdir_path(&fs, "Archive 2026") == 0, "rmdir renamed dir");

	/* Overwrite an existing long file and delete it. */
	check(write_str(&fs, "hello long name.txt", "changed contents\n") == 0,
	      "overwrite long");
	r = read_path(&fs, "hello long name.txt", buf, sizeof(buf) - 1);
	check(r == 17 && !memcmp(buf, "changed contents\n", 17),
	      "read overwritten long");
	check(unlink_path(&fs, "hello long name.txt") == 0,
	      "unlink long");
	check(fat_stat(&fs, "hello long name.txt", 0, 0) != 0,
	      "unlinked long gone");
	for (i = 0; i < 20; i++) {
		char p[64];

		sprintf(p, "recreated long file %02d.txt", i);
		if (write_str(&fs, p, "ok\n") != 0) {
			check(0, "recreated write");
			break;
		}
	}
	for (i = 0; i < 20; i++) {
		char p[64];

		sprintf(p, "recreated long file %02d.txt", i);
		if (unlink_path(&fs, p) != 0) {
			check(0, "recreated unlink");
			break;
		}
	}

	/* Directory growth: create more long entries than one cluster holds. */
	check(mkdir_path(&fs, "many long files") == 0, "mkdir many");
	for (i = 0; i < 40; i++) {
		char p[96];

		sprintf(p, "many long files/generated file name %02d.txt", i);
		if (write_str(&fs, p, "x") != 0) {
			printf("FAIL: write %s\n", p);
			fails++;
			break;
		}
	}
	for (i = 0; i < 40; i++) {
		char p[96];

		sprintf(p, "many long files/generated file name %02d.txt", i);
		if (unlink_path(&fs, p) != 0) {
			printf("FAIL: unlink %s\n", p);
			fails++;
			break;
		}
	}
	check(rmdir_path(&fs, "many long files") == 0, "rmdir many");

	/* Large file content (multiple clusters). */
	{
		unsigned char *big = malloc(300 * 1024);
		unsigned int k;

		for (k = 0; k < 300 * 1024; k++)
			big[k] = (unsigned char)(k * 7 + 3);
		check(write_path(&fs, "a big data file.bin", big,
				 300 * 1024) == 0, "write big");
		r = read_path(&fs, "a big data file.bin", big, 300 * 1024);
		check(r == 300 * 1024, "read big size");
		for (k = 0; k < 300 * 1024; k++)
			if (big[k] != (unsigned char)(k * 7 + 3))
				break;
		check(k == 300 * 1024, "read big data");
		free(big);
	}

	/* fd API: partial writes, seeks past EOF, zero gaps and truncate. */
	{
		struct fat_handle h, h2;
		unsigned int rootdir;
		unsigned char *tmp = malloc(4096);
		unsigned int k;

		memset(tmp, 0, 4096);
		check(fat_resolve_dir(&fs, "", &rootdir) == 0, "fd resolve root");
		check(fat_handle_open(&fs, &h, rootdir, "fd test.bin",
				      SYS_O_CREAT | SYS_O_RDWR) == 0,
		      "fd create");
		check(fat_handle_open(&fs, &h2, rootdir, "fd test.bin",
				      SYS_O_CREAT | SYS_O_EXCL) == FAT_EEXIST,
		      "fd excl");
		check(fat_handle_write(&fs, &h, 0, "hello", 5) == 5,
		      "fd write head");
		check(fat_handle_write(&fs, &h, 10, "world", 5) == 5,
		      "fd write past eof");
		memset(tmp, 0, 32);
		check(fat_handle_read(&fs, &h, 0, tmp, 32) == 15,
		      "fd read size");
		check(!memcmp(tmp, "hello\0\0\0\0\0world", 15),
		      "fd zero gap");
		for (k = 0; k < 64; k++)
			tmp[k] = (unsigned char)(0xA0 + k);
		check(fat_handle_write(&fs, &h, 2040, tmp, 64) == 64,
		      "fd write across cluster");
		check(fat_handle_truncate(&fs, &h, 2050) == 0,
		      "fd truncate shrink");
		memset(tmp, 0xEE, 32);
		check(fat_handle_read(&fs, &h, 2040, tmp, 10) == 10 &&
		      tmp[0] == 0xA0 && tmp[9] == 0xA9,
		      "fd read after shrink");
		check(fat_handle_read(&fs, &h, 2050, tmp, 10) == 0,
		      "fd read past new eof");
		check(fat_handle_truncate(&fs, &h, 2100) == 0,
		      "fd truncate grow");
		memset(tmp, 0xEE, 64);
		check(fat_handle_read(&fs, &h, 2050, tmp, 50) == 50,
		      "fd read grown");
		for (k = 0; k < 50; k++)
			if (tmp[k]) break;
		check(k == 50, "fd truncate grow zeros");
		check(fat_handle_refresh(&fs, &h2) == 0 && h2.size == 2100,
		      "fd second handle sees size");
		check(fat_handle_read(&fs, &h2, 0, tmp, 5) == 5 &&
		      !memcmp(tmp, "hello", 5), "fd second handle reads");
		check(fat_handle_write(&fs, &h2, 1, "E", 1) == 1,
		      "fd second handle write");
		memset(tmp, 0, 8);
		check(fat_handle_read(&fs, &h, 0, tmp, 5) == 5 &&
		      !memcmp(tmp, "hEllo", 5), "fd coherence");
		check(fat_handle_truncate(&fs, &h, 0) == 0 &&
		      fat_handle_refresh(&fs, &h2) == 0 && h2.size == 0,
		      "fd truncate zero");
		free(tmp);
	}

	{
		struct list_check lc;
		unsigned int rootdir;

		memset(&lc, 0, sizeof(lc));
		list_ctx_current = &lc;
		check(fat_resolve_dir(&fs, "", &rootdir) == 0,
		      "resolve root");
		r = fat_list_dir(&fs, rootdir, list_cb_check);
		check(r == 0 && lc.found_long == 1 && lc.long_seen > 0 &&
		      lc.short_seen >= 1, "list long names");
	}
	r = fat_mount(&test_dev, 2048, &fs);
	check(r == 0, "remount");
	r = read_path(&fs, "LongFileNameTwo.txt", buf, sizeof(buf) - 1);
	check(r == 4 && !memcmp(buf, "two\n", 4), "read after remount");
	r = read_path(&fs, "caf\xc3\xa9 menu.txt", buf, sizeof(buf) - 1);
	check(r == 7 && !memcmp(buf, "coffee\n", 7), "utf8 after remount");
	r = fat_stat(&fs, "a big data file.bin", &type, &i);
	check(r == 0 && type == 300 * 1024 && i == 0, "stat big after remount");

	if (getenv("FAT_TEST_IMG")) {
		FILE *f = fopen(getenv("FAT_TEST_IMG"), "wb");

		if (f) {
			fwrite(test_disk, 512, test_sectors, f);
			fclose(f);
		}
	}

	/* FAT12: 1.44 MiB-style small cluster chain. */
	free(test_disk);
	test_sectors = 2048 + 2880;
	test_disk = calloc(1, (size_t)test_sectors * 512);
	test_dev.total_sectors = test_sectors;
	r = fat_format_partition(&test_dev, 2048, 2880, "NEBOSDATA", &type);
	check(r == 0 && type == 12, "format FAT12");
	if (r == 0) {
		r = fat_mount(&test_dev, 2048, &fs);
		check(r == 0, "mount FAT12");
		if (r == 0)
			mini_suite(&fs);
	}

	/* FAT32: manually built image with 512-byte clusters. */
	free(test_disk);
	test_sectors = 70000;
	test_disk = calloc(1, (size_t)test_sectors * 512);
	test_dev.total_sectors = test_sectors;
	build_fat32_image();
	r = fat_mount(&test_dev, 0, &fs);
	check(r == 0 && fs.type == FAT32, "mount FAT32");
	if (r == 0 && fs.type == FAT32) {
		mini_suite(&fs);
		check(mkdir_path(&fs, "FAT32 long directory") == 0,
		      "fat32 mkdir nested");
		check(write_str(&fs, "FAT32 long directory/inside.txt",
				"32\n") == 0, "fat32 nested");
		r = read_path(&fs, "FAT32 long directory/inside.txt", buf,
			      sizeof(buf) - 1);
		check(r == 3 && !memcmp(buf, "32\n", 3), "fat32 read nested");
	}
	free(test_disk);

	printf(fails ? "fat_test: FAILED (%d)\n" : "fat_test: ok\n", fails);
	return fails ? 1 : 0;
}
