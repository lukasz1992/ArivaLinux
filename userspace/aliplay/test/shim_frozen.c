/* shim_frozen.c: the frozen tsplay/ decoders have no state block: audio_dec_open() is a no-op there */
int audio_dec_open(void)
{
    return 0;
}
