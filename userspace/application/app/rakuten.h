/* rakuten.h: Rakuten TV's free live channels (rakuten.c): the scanner that makes the list, the programmes of the next
 * three hours from the same service, and the page.  The streams are played by web.c, which asks here for the address. */
#ifndef APPLICATION_RAKUTEN_H
#define APPLICATION_RAKUTEN_H

#include <stddef.h>
#include <time.h>

#define RAKUTEN_MAX	160		/* channels on the list at most */

/* one channel, as its line of the list file reads */
struct rakuten { char name[48], id[64], cls[8], lang[4]; };

int rakuten_entries(void);				/* the channels on the list (the file's lines) */
const char *rakuten_name(int i);
const char *rakuten_now(int i);				/* the programme on now, NULL when the guide does not say */
/* the request for the address of the stream of channel i: the URL, and the JSON body to post to it */
void rakuten_request(int i, char *url, size_t un, char *body, size_t bn);
int rakuten_stream(const char *file, char *url, size_t n);	/* the address of the stream from the reply; 0: found */
void rakuten_tick(void);				/* the lists and the guide that are on their way; from the main loop */

#endif
