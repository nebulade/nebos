/* Host-side sender for nebos `kexec` / `cmds-dev`.
 *
 * Kernel + rootfs protocol (serial, no handshake; the kernel auto-detects it):
 *   4 bytes: magic "KXE2" (LE)
 *   4 bytes: entry address (LE)
 *   4 bytes: kernel_size (LE)
 *   4 bytes: pack_size (LE)      -- 0 keeps the running rootfs
 *   N bytes: kernel.bin
 *   M bytes: rootfs pack (cmds_pack_gz.bin; may be omitted)
 *   1 byte:  checksum (sum of both payloads mod 256)
 *
 * Runtime pack replacement (`--payload`) keeps the old 12-byte framing:
 *   "KXNP", 0, pack_size, pack data, checksum.
 *
 * Usage: kexec_send <device> <baud> <entry_hex> <kernel> [pack]
 *        kexec_send --payload <device> <baud> <file>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <stdint.h>

static void put32le(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v & 0xFF);
	p[1] = (unsigned char)((v >> 8) & 0xFF);
	p[2] = (unsigned char)((v >> 16) & 0xFF);
	p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static unsigned char *read_file(const char *path, long *size)

{
	FILE *fp = fopen(path, "rb");
	unsigned char *data;
	long n;

	if (!fp) {
		perror(path);
		exit(1);
	}
	fseek(fp, 0, SEEK_END);
	n = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	if (n <= 0) {
		fprintf(stderr, "%s: empty file\n", path);
		fclose(fp);
		exit(1);
	}
	data = malloc((size_t)n);
	if (!data || fread(data, 1, (size_t)n, fp) != (size_t)n) {
		fprintf(stderr, "%s: read failed\n", path);
		fclose(fp);
		free(data);
		exit(1);
	}
	fclose(fp);
	*size = n;
	return data;
}

static speed_t baud_to_speed(const char *baud)
{
	int n = atoi(baud);

	switch (n) {
	case 9600:   return B9600;
	case 19200:  return B19200;
	case 38400:  return B38400;
	case 57600:  return B57600;
	case 115200: return B115200;
	case 230400: return B230400;
	default:     return 0;
	}
}

int main(int argc, char *argv[])
{
	int fd;
	unsigned char *kdata, *pdata = 0;
	long ksize, psize = 0;
	unsigned int cksum = 0;
	unsigned char hdr[16];
	struct termios tty;
	speed_t sp;
	uint32_t entry;
	const char *dev, *baud, *file, *pack_file = 0;
	int payload = 0;

	if (argc > 1 && strcmp(argv[1], "--payload") == 0) {
		if (argc != 5) {
			fprintf(stderr, "Usage: %s --payload <device> <baud> <file>\n",
				argv[0]);
			return 1;
		}
		payload = 1;
		dev = argv[2];
		baud = argv[3];
		file = argv[4];
		entry = 0;
	} else {
		if (argc != 5 && argc != 6) {
			fprintf(stderr, "Usage: %s <device> <baud> <entry_hex> "
				"<kernel> [pack]\n", argv[0]);
			return 1;
		}
		dev = argv[1];
		baud = argv[2];
		entry = (uint32_t)strtoul(argv[3], NULL, 16);
		file = argv[4];
		if (argc == 6)
			pack_file = argv[5];
	}

	kdata = read_file(file, &ksize);
	if (pack_file)
		pdata = read_file(pack_file, &psize);

	for (long i = 0; i < ksize; i++)
		cksum += kdata[i];
	for (long i = 0; i < psize; i++)
		cksum += pdata[i];
	cksum &= 0xFF;

	fd = open(dev, O_RDWR | O_NOCTTY);
	if (fd < 0) {
		perror("open");
		if (pdata)
			free(pdata);
		free(kdata);
		return 1;
	}

	memset(&tty, 0, sizeof(tty));
	if (tcgetattr(fd, &tty) != 0) {
		perror("tcgetattr");
		if (pdata)
			free(pdata);
		free(kdata);
		close(fd);
		return 1;
	}
	sp = baud_to_speed(baud);
	if (sp == 0) {
		fprintf(stderr, "%s: unsupported baud rate\n", baud);
		if (pdata)
			free(pdata);
		free(kdata);
		close(fd);
		return 1;
	}
	if (cfsetispeed(&tty, sp) != 0 || cfsetospeed(&tty, sp) != 0) {
		perror("cfsetispeed");
		if (pdata)
			free(pdata);
		free(kdata);
		close(fd);
		return 1;
	}
	tty.c_cflag = (tty.c_cflag & ~CSIZE) | CS8;
	tty.c_cflag |= CLOCAL | CREAD;
	tty.c_cflag &= ~(PARENB | PARODD | CRTSCTS | CSTOPB);
	tty.c_iflag &= ~(IXON | IXOFF | IXANY | IGNBRK | BRKINT | ICRNL | INLCR);
	tty.c_oflag &= ~OPOST;
	tty.c_lflag = 0;
	tty.c_cc[VMIN] = 1;
	tty.c_cc[VTIME] = 0;
	if (tcsetattr(fd, TCSANOW, &tty) != 0) {
		perror("tcsetattr");
		if (pdata)
			free(pdata);
		free(kdata);
		close(fd);
		return 1;
	}

	if (payload)
		fprintf(stderr, "Sending %ld bytes (command pack)...\n", ksize);
	else
		fprintf(stderr, "Sending kernel %ld + rootfs %ld bytes "
			"(entry 0x%08x)...\n", ksize, psize, entry);

	if (payload) {
		memcpy(hdr, "KXNP", 4);
		put32le(hdr + 4, 0);
		put32le(hdr + 8, (uint32_t)ksize);
		for (int i = 0; i < 12; i++) {
			if (write(fd, hdr + i, 1) != 1) {
				perror("write header");
				goto fail;
			}
			tcdrain(fd);
			usleep(20000);
		}
	} else {
		memcpy(hdr, "KXE2", 4);
		put32le(hdr + 4, entry);
		put32le(hdr + 8, (uint32_t)ksize);
		put32le(hdr + 12, (uint32_t)psize);
		for (int i = 0; i < 16; i++) {
			if (write(fd, hdr + i, 1) != 1) {
				perror("write header");
				goto fail;
			}
			tcdrain(fd);
			usleep(20000);
		}
	}
	tcdrain(fd);

	/* The board's idle PIT polls the UART at 100 Hz, so the header is sent
	 * one byte per 20 ms: a back-to-back 16-byte header can overrun the
	 * 16550 FIFO before the WM loop sees the magic.  Once the receiver
	 * process runs the PIT is at 1 kHz and the payload is safe, but hold
	 * it back long enough for the WM loop to spawn that process. */
	usleep(2000000);

	if (write(fd, kdata, (size_t)ksize) != ksize) {
		perror("write kernel");
		goto fail;
	}
	if (pdata && write(fd, pdata, (size_t)psize) != psize) {
		perror("write rootfs");
		goto fail;
	}
	tcdrain(fd);

	hdr[0] = (unsigned char)cksum;
	if (write(fd, hdr, 1) != 1) {
		perror("write checksum");
		goto fail;
	}
	tcdrain(fd);

	fprintf(stderr, "Done.\n");
	if (pdata)
		free(pdata);
	free(kdata);
	close(fd);
	return 0;

fail:
	if (pdata)
		free(pdata);
	free(kdata);
	close(fd);
	return 1;
}
