/* keep.c: what outlives the program apart from the settings: the guide, in the settings' flash (jffs2
 * compresses it).  And the clock from the network. */
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "ui.h"
#include "../dvb/epg.h"
#include "../svc/net.h"

#define CLOCK_SET 1700000000

static int loaded;

void ui_epg_save(void)
{
	/* frozen: erased or restored: what is in memory does not go back */
	if (loaded && !db_frozen())
		epg_save(ui_time());
}

static void ui_epg_load(void)
{
	char path[128];

	db_conf_path("epg", path, sizeof(path));	/* (of versions before: other contents, smaller) */
	unlink(path);
	db_conf_path("guide", path, sizeof(path));
	epg_file(path, ui_time());
}

static int ntp_ok;		/* the network has given the time within the last 7 h */

int ui_ntp_fresh(void)
{
	return ntp_ok;
}

/* the guide once the clock is right; NTP every minute until it answers, then every 6 h */
void ui_time_tick(uint32_t now)
{
	static struct fetch f = FETCH_INIT;
	static uint32_t next = 1, got;
	static int waiting;

	if (!loaded && time(NULL) > CLOCK_SET) {
		loaded = 1;
		ui_epg_load();
	}
	if (loaded && !db_frozen())
		epg_step(ui_time(), gfx_now() - ui_key_at >= 5000);
	if (f.job)
		fetch_poll(&f);
	if (waiting && !f.job) {
		waiting = 0;
		if (f.done && !f.status) {
			ntp_ok = 1;
			got = now;
			next = now + 6 * 3600000u;
		}
	}
	if (ntp_ok && now - got > 7 * 3600000u)
		ntp_ok = 0;			/* the satellite's time again */
	if ((int32_t)(now - next) < 0)
		return;
	fetch_kill(&f);
	fetch_get(&f, "ntp://pool.ntp.org", NULL, "/dev/null");
	waiting = 1;
	next = now + 60000u;
}
