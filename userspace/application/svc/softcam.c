/* softcam.c: see softcam.h.  The softcam is told the whole list of programmes to descramble each time: the one being
 * watched and the one being recorded.  The connection is opened anew for each list and kept while there is something to descramble; closing it ends the job. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include "softcam.h"
#include "sock.h"
#include "../dvb/dvb.h"

#define CAMD_SOCK "/tmp/camd.socket"
#define MSG 1100

static struct sock sk = SOCK_INIT;
static struct prog { uint8_t msg[MSG]; int len; } view, rec;
static int rec_sid;

static const char *path(void)
{
#ifdef GFX_HOST
	const char *e = getenv("APP_CAMD");

	return e ? e : "";
#else
	return CAMD_SOCK;
#endif
}

static int sid_of(const struct prog *p)
{
	return p->len > 9 ? p->msg[7] << 8 | p->msg[8] : 0;
}

/* ca_pmt_list_management: 1 first, 2 last, 3 only */
static void send_list(void)
{
	struct prog *list[2];
	int n = 0, i;

	sock_close(&sk);
	if (view.len)
		list[n++] = &view;
	if (rec.len && sid_of(&rec) != sid_of(&view))
		list[n++] = &rec;
	if (!n || !sock_connect(&sk, path()))
		return;
	for (i = 0; i < n; i++) {
		char bytes[MSG];

		memcpy(bytes, list[i]->msg, list[i]->len);
		bytes[6] = n == 1 ? 3 : i ? 2 : 1;
		/* camd may have gone: no SIGPIPE */
		if (send(sk.fd, bytes, list[i]->len, MSG_NOSIGNAL) != list[i]->len) {
			sock_close(&sk);
			return;
		}
	}
}

int softcam_watch(const uint8_t *pmt, int len)
{
	view.len = si_ca_pmt(pmt, len, view.msg, MSG);
	if (view.len && sid_of(&view) == rec_sid)
		rec = view;
	send_list();
	return view.len && sk.fd >= 0;
}

void softcam_off(void)
{
	view.len = 0;
	send_list();
}

void softcam_record(int sid)
{
	rec_sid = sid;
	if (!sid)
		rec.len = 0;
	else if (sid_of(&view) == sid)
		rec = view;
	send_list();
}

static void ignore(const char *line)
{
	(void)line;
}

void softcam_tick(uint32_t now)
{
	static uint32_t tried;

	if (sk.fd >= 0)
		sock_read(&sk, ignore);		/* closes when the other end has */
	if (sk.fd < 0 && (view.len || rec.len) && now - tried >= 3000) {
		tried = now;
		send_list();
	}
}

int softcam_active(void)
{
	return view.len && sk.fd >= 0;
}
