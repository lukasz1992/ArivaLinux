/*
 * alimedia: universal TS/source parser for the ALi C3503D Linux port.
 *
 * It reads 188-byte TS packets from a file, /dev/dvb/adapter0/dvr0 or UDP,
 * parses PAT/PMT, lets the operator select video/audio PIDs (CLI or stdin),
 * and extracts PES payloads for the video and audio decoders.  The decoder
 * back ends (MPEG-2 / AVC / MP2) are separate modules; this layer owns the
 * stream selection and the PCR/PTS timeline.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define TS_SIZE		188
#define MAX_PIDS	64
#define MAX_STREAMS	32

struct stream {
	uint16_t pid;
	uint8_t type;
	char kind[16];		/* "video", "audio", "other" */
};

struct source {
	int fd;			/* file or dvr0 */
	int udp;		/* UDP socket, or -1 */
};

struct demux {
	struct stream streams[MAX_STREAMS];
	unsigned int nstreams;
	uint16_t pmt_pid;
	uint16_t video_pid, audio_pid;
	int program;
	uint64_t pcr;
	uint64_t pts_video, pts_audio;
	uint32_t packets, video_bytes, audio_bytes;
};

static void set_nonblock(int fd)
{
	int flags = fcntl(fd, F_GETFL);

	if (flags >= 0)
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void usage(const char *name)
{
	fprintf(stderr,
		"usage: %s [-i FILE|dvr0|udp:PORT] [-p PROGRAM] [-v PID] [-a PID]\n"
		"          [-o PREFIX] [-q]\n"
		"  stdin commands: 'pids' list streams, 'video PID', 'audio PID',\n"
		"                  'program N', 'quit'\n",
		name);
}

static int src_open(struct source *s, const char *path)
{
	memset(s, 0, sizeof(*s));
	s->udp = -1;
	if (!strcmp(path, "dvr0") || path[0] == '/') {
		s->fd = open(!strcmp(path, "dvr0") ? "/dev/dvb/adapter0/dvr0" : path, O_RDONLY);
		if (s->fd < 0) {
			perror("open source");
			return -1;
		}
	} else if (!strncmp(path, "udp:", 4)) {
		int port = atoi(path + 4);
		struct sockaddr_in addr;

		s->udp = socket(AF_INET, SOCK_DGRAM, 0);
		if (s->udp < 0) {
			perror("socket");
			return -1;
		}
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
		addr.sin_port = htons(port);
		if (bind(s->udp, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
			perror("bind");
			return -1;
		}
	} else {
		fprintf(stderr, "unknown source '%s'\n", path);
		return -1;
	}
	return 0;
}

static int src_read(struct source *s, uint8_t *pkt)
{
	size_t n_read = 0;

	if (s->udp >= 0) {
		ssize_t n = recv(s->udp, pkt, TS_SIZE, 0);
		return n == TS_SIZE ? 0 : -1;
	}
	/* no intermediate buffer: one read() per TS packet */
	while (n_read < TS_SIZE) {
		ssize_t n = read(s->fd, pkt + n_read, TS_SIZE - n_read);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		n_read += (size_t)n;
	}
	return 0;
}

static uint16_t pid_of(const uint8_t *p)
{
	return (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
}

static const uint8_t *payload(const uint8_t *p)
{
	if (p[3] & 0x40) {			/* adaptation field */
		unsigned int len = p[4];

		if (len > TS_SIZE - 5)
			return NULL;
		return p + 5 + len;
	}
	return p + 4;
}

static uint64_t get_pts(const uint8_t *p)
{
	return ((uint64_t)(p[0] >> 1 & 7) << 30) |
	       ((uint64_t)p[1] << 22) | ((uint64_t)(p[2] >> 1) << 15) |
	       ((uint64_t)p[3] << 7) | (p[4] >> 1);
}

static const char *stream_kind(uint8_t type)
{
	switch (type) {
	case 0x02: case 0x1B: return "video";
	case 0x03: case 0x04: case 0x0F: case 0x11: return "audio";
	default: return "other";
	}
}

static struct stream *find_stream(struct demux *d, uint16_t pid)
{
	unsigned int i;

	for (i = 0; i < d->nstreams; i++)
		if (d->streams[i].pid == pid)
			return &d->streams[i];
	return NULL;
}

static void add_stream(struct demux *d, uint16_t pid, uint8_t type)
{
	struct stream *s = find_stream(d, pid);

	if (s) {
		s->type = type;
		return;
	}
	if (d->nstreams >= MAX_STREAMS)
		return;
	s = &d->streams[d->nstreams++];
	s->pid = pid;
	s->type = type;
	strncpy(s->kind, stream_kind(type), sizeof(s->kind) - 1);
	if (!strcmp(s->kind, "video") && !d->video_pid)
		d->video_pid = pid;
	if (!strcmp(s->kind, "audio") && !d->audio_pid)
		d->audio_pid = pid;
}

static void parse_pat(struct demux *d, const uint8_t *p, int quiet)
{
	unsigned int i, len, sec;

	if (!(p[0] & 0x80))		/* section_syntax_indicator */
		return;
	len = ((p[1] & 0x0F) << 8) | p[2];
	if (len < 9 || len > TS_SIZE - 5)
		return;
	sec = 8;
	for (i = 0; i + 4 <= len - 4; i += 4) {
		uint16_t prog = (p[sec + i] << 8) | p[sec + i + 1];
		uint16_t pid = (uint16_t)(((p[sec + i + 2] & 0x1F) << 8) | p[sec + i + 3]);

		if (d->program && prog != d->program)
			continue;
		if (!d->pmt_pid || prog == d->program)
			d->pmt_pid = pid;
		if (!quiet)
			printf("PAT: program %u -> PMT PID 0x%04x\n", prog, pid);
	}
}

static void parse_pmt(struct demux *d, const uint8_t *p, int quiet)
{
	unsigned int len, i, info_len, end;

	if (!(p[0] & 0x80))
		return;
	len = ((p[1] & 0x0F) << 8) | p[2];
	if (len < 13 || len > TS_SIZE - 5)
		return;
	info_len = ((p[10] & 0x0F) << 8) | p[11];
	i = 12 + info_len;
	end = len - 4;
	while (i + 5 <= end) {
		uint8_t type = p[i];
		uint16_t pid = (uint16_t)(((p[i + 1] & 0x1F) << 8) | p[i + 2]);
		unsigned int elen = ((p[i + 3] & 0x0F) << 8) | p[i + 4];

		if (pid && pid != 0x1FFF)
			add_stream(d, pid, type);
		if (!quiet)
			printf("PMT: PID 0x%04x type 0x%02x %s\n", pid, type, stream_kind(type));
		i += 5 + elen;
	}
}

/* PES payload collector for one PID */
struct pes {
	uint16_t pid;
	uint8_t buf[16384];
	size_t len;
	uint64_t pts;
};

static void pes_reset(struct pes *p)
{
	p->len = 0;
	p->pts = 0;
}

static int pes_push(struct pes *p, const uint8_t *data, size_t n, int first,
		    void (*out)(const uint8_t *, size_t, uint64_t, void *), void *arg)
{
	if (first) {
		if (p->len)
			out(p->buf, p->len, p->pts, arg);
		pes_reset(p);
		if (n < 9 || data[0] || data[1] || data[2] != 1) {
			pes_reset(p);
			return 0;
		}
		p->pts = 0;
		if (data[7] & 0x80) {		/* PTS only */
			p->pts = get_pts(data + 9);
			n -= 5;
			data += 5;
		} else if ((data[7] & 0xC0) == 0xC0) {
			p->pts = get_pts(data + 9);
			n -= 10;
			data += 10;
		}
		pes_reset(p);
		p->pts = 0;
	}
	if (p->len + n > sizeof(p->buf))
		n = sizeof(p->buf) - p->len;
	if (n) {
		memcpy(p->buf + p->len, data, n);
		p->len += n;
	}
	if (!first && n == 0 && p->len) {
		out(p->buf, p->len, p->pts, arg);
		pes_reset(p);
	}
	return 0;
}

static void write_es(const uint8_t *data, size_t n, uint64_t pts, void *arg)
{
	FILE *f = arg;

	(void)pts;
	if (f)
		fwrite(data, 1, n, f);
}

static void print_pids(struct demux *d)
{
	unsigned int i;

	printf("PMT 0x%04x, video 0x%04x, audio 0x%04x\n",
	       d->pmt_pid, d->video_pid, d->audio_pid);
	for (i = 0; i < d->nstreams; i++)
		printf("  [%u] PID 0x%04x type 0x%02x %s%s%s\n", i,
		       d->streams[i].pid, d->streams[i].type, d->streams[i].kind,
		       d->streams[i].pid == d->video_pid ? " (selected VIDEO)" : "",
		       d->streams[i].pid == d->audio_pid ? " (selected AUDIO)" : "");
}

static int cli(struct demux *d)
{
	char line[128], cmd[32], arg[32];

	if (!fgets(line, sizeof(line), stdin))
		return 0;
	if (sscanf(line, "%31s %31s", cmd, arg) < 1)
		return 0;
	if (!strcmp(cmd, "pids"))
		print_pids(d);
	else if (!strcmp(cmd, "video") && arg[0])
		d->video_pid = (uint16_t)strtoul(arg, NULL, 0);
	else if (!strcmp(cmd, "audio") && arg[0])
		d->audio_pid = (uint16_t)strtoul(arg, NULL, 0);
	else if (!strcmp(cmd, "program") && arg[0])
		d->program = atoi(arg);
	else if (!strcmp(cmd, "quit"))
		return 1;
	else
		fprintf(stderr, "unknown command '%s'\n", cmd);
	return 0;
}

int main(int argc, char **argv)
{
	const char *path = "dvr0", *prefix = NULL;
	setvbuf(stdout, NULL, _IONBF, 0);
	struct source src;
	struct demux d;
	static struct pes vp, ap;	/* 2 x 16 KiB: not on the 32 KiB stack */
	FILE *vf = NULL, *af = NULL;
	uint8_t pkt[TS_SIZE];
	int quiet = 0, opt;

	while ((opt = getopt(argc, argv, "i:p:v:a:o:qh")) != -1) {
		switch (opt) {
		case 'i': path = optarg; break;
		case 'p': d.program = atoi(optarg); break;
		case 'v': d.video_pid = (uint16_t)strtoul(optarg, NULL, 0); break;
		case 'a': d.audio_pid = (uint16_t)strtoul(optarg, NULL, 0); break;
		case 'o': prefix = optarg; break;
		case 'q': quiet = 1; break;
		default: usage(argv[0]); return 2;
		}
	}
	memset(&d, 0, sizeof(d));
	memset(&vp, 0, sizeof(vp));
	memset(&ap, 0, sizeof(ap));
	/* re-apply options after the memset */
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-p") && i + 1 < argc) d.program = atoi(argv[++i]);
		if (!strcmp(argv[i], "-v") && i + 1 < argc) d.video_pid = (uint16_t)strtoul(argv[++i], NULL, 0);
		if (!strcmp(argv[i], "-a") && i + 1 < argc) d.audio_pid = (uint16_t)strtoul(argv[++i], NULL, 0);
	}
	vp.pid = d.video_pid;
	ap.pid = d.audio_pid;
	if (src_open(&src, path))
		return 1;
	if (prefix) {
		char name[256];

		snprintf(name, sizeof(name), "%s.video.es", prefix);
		vf = fopen(name, "wb");
		snprintf(name, sizeof(name), "%s.audio.es", prefix);
		af = fopen(name, "wb");
	}
	set_nonblock(STDIN_FILENO);
	while (src_read(&src, pkt) == 0) {
		uint16_t pid = pid_of(pkt);
		const uint8_t *pl = payload(pkt);

		if (!pl)
			continue;
		if (cli(&d))
			break;
		if (pid == 0) {
			parse_pat(&d, pl, quiet);
			continue;
		}
		if (d.pmt_pid && pid == d.pmt_pid) {
			parse_pmt(&d, pl, quiet);
			continue;
		}
		d.packets++;
		if (!(d.packets % 1000))
			printf("alimedia: %u packets\n", d.packets);
		if (pid == d.video_pid) {
			unsigned int n = TS_SIZE - (size_t)(pl - pkt);

			d.video_bytes += n;
			pes_push(&vp, pl, n, pkt[1] & 0x40, write_es, vf);
		} else if (pid == d.audio_pid) {
			unsigned int n = TS_SIZE - (size_t)(pl - pkt);

			d.audio_bytes += n;
			pes_push(&ap, pl, n, pkt[1] & 0x40, write_es, af);
		}
	}
	printf("alimedia: %u TS packets, video %u bytes, audio %u bytes, V 0x%04x A 0x%04x\n",
	       d.packets, d.video_bytes, d.audio_bytes, d.video_pid, d.audio_pid);
	if (vf) fclose(vf);
	if (af) fclose(af);
	return 0;
}
