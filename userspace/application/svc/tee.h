/* tee.h: between a radio stream that is being fetched and the player: a thread hands the data on and, for a pause,
 * lets it wait on the disk.  Nothing here waits for the network or the player. */
#ifndef APPLICATION_TEE_H
#define APPLICATION_TEE_H

int tee_start(int in);		/* in is taken; the descriptor for the player, -1: failed */
void tee_stop(void);		/* the file is closed, removed by the caller */
/* from now on the player is fed through the file (at most gb GiB): it can stand still and loses nothing; 0: started */
int tee_delay(const char *path, int gb);
int tee_delaying(void);

#endif
