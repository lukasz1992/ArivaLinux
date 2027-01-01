/* Keymap of the Ferguson RCU540 remote control. */
#include <linux/module.h>
#include <media/rc-map.h>

/*
 * Ferguson RCU540 remote (shipped with the Ariva 54 and its relatives):
 * NEC, address 0x02 (scancode 0x02cc), as the receiver decodes it (MSC_SCAN read
 * on the box).  The command bytes are those of the A54 firmware's key table
 * (g_itou_key_tab); the names were checked by pressing the keys, the digits,
 * arrows and colour keys excepted.
 */
static struct rc_map_table rcu540_keys[] = {
	{ 0x0244, KEY_NUMERIC_0 }, { 0x0212, KEY_NUMERIC_1 },
	{ 0x0216, KEY_NUMERIC_2 }, { 0x0202, KEY_NUMERIC_3 },
	{ 0x021a, KEY_NUMERIC_4 }, { 0x021e, KEY_NUMERIC_5 },
	{ 0x0203, KEY_NUMERIC_6 }, { 0x020f, KEY_NUMERIC_7 },
	{ 0x020b, KEY_NUMERIC_8 }, { 0x0207, KEY_NUMERIC_9 },
	{ 0x024d, KEY_LEFT }, { 0x025d, KEY_RIGHT },
	{ 0x0241, KEY_UP }, { 0x0245, KEY_DOWN },
	{ 0x0211, KEY_OK }, { 0x0250, KEY_MENU }, { 0x0201, KEY_EXIT },
	{ 0x020e, KEY_POWER }, { 0x0240, KEY_MUTE },
	{ 0x0246, KEY_PAUSE }, { 0x020a, KEY_TV },		/* TV/Radio */
	{ 0x0258, KEY_INFO },
	{ 0x021d, KEY_CHANNELUP }, { 0x0280, KEY_CHANNELDOWN },
	{ 0x0251, KEY_VOLUMEUP }, { 0x0259, KEY_VOLUMEDOWN },
	{ 0x025c, KEY_PAGEUP }, { 0x0254, KEY_PAGEDOWN },
	{ 0x0248, KEY_EPG },
	{ 0x0213, KEY_RED },		/* also TEXT */
	{ 0x0217, KEY_GREEN },	/* also AUDIO */
	{ 0x021b, KEY_YELLOW },	/* also SUBTITLE */
	{ 0x021f, KEY_BLUE },		/* also FIND */
	{ 0x0205, KEY_FAVORITES }, { 0x0249, KEY_SWITCHVIDEOMODE },
	{ 0x0206, KEY_SLEEP },	/* ? */
	{ 0x0256, KEY_EDIT },		/* the white key */
	{ 0x0255, KEY_RECORD }, { 0x024a, KEY_STOP }, { 0x020d, KEY_PLAY },
	{ 0x0242, KEY_REWIND }, { 0x025a, KEY_FASTFORWARD },
	{ 0x0208, KEY_ZOOM },		/* ratio */
	{ 0x0209, KEY_F3 },
	{ 0x024c, KEY_F4 },
	{ 0x020c, KEY_PVR },		/* the recordings */
	{ 0x0260, KEY_OPTION },	/* ? */
};

static struct rc_map_list rcu540_map = {
	.map = {
		.scan    = rcu540_keys,
		.size    = ARRAY_SIZE(rcu540_keys),
		.rc_type = RC_TYPE_NEC,
		.name    = RC_MAP_FERGUSON_RCU540,
	}
};

static int __init init_rc_map_rcu540(void)
{
	return rc_map_register(&rcu540_map);
}

static void __exit exit_rc_map_rcu540(void)
{
	rc_map_unregister(&rcu540_map);
}

module_init(init_rc_map_rcu540)
module_exit(exit_rc_map_rcu540)

MODULE_LICENSE("GPL");
