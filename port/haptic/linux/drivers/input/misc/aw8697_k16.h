/* SPDX-License-Identifier: GPL-2.0-or-later */
/* K16 effect numbering, gain and firmware map from Xiaomi's aw8697_haptic_k16.
 * Copyright (c) 2021 AWINIC Technology CO., LTD
 */
#ifndef _AW8697_K16_H
#define _AW8697_K16_H

#define K16_RAM_FILE		"aw8697_haptic.bin"
#define K16_RTP_FIRST		10
#define K16_LOOP_WAVE		(K16_RTP_FIRST + 1)
#define K16_MAX_GAIN		128
#define K16_RTP_MAX_MS		30000
#define K16_SAMPLES_PER_MS	24

/* Indexed by the HAL effect ID, not by file number. No raw stream slot. */
static const char *const k16_rtp_files[] = {
	[10 ... 20] = "aw8697_rtp_1.bin",
	[21] = "AcousticGuitar_RTP.bin",
	[22] = "Blues_RTP.bin",
	[23] = "Candy_RTP.bin",
	[24] = "Carousel_RTP.bin",
	[25] = "Celesta_RTP.bin",
	[26] = "Childhood_RTP.bin",
	[27] = "Country_RTP.bin",
	[28] = "Cowboy_RTP.bin",
	[29] = "Echo_RTP.bin",
	[30] = "Fairyland_RTP.bin",
	[31] = "Fantasy_RTP.bin",
	[32] = "Field_Trip_RTP.bin",
	[33] = "Glee_RTP.bin",
	[34] = "Glockenspiel_RTP.bin",
	[35] = "Ice_Latte_RTP.bin",
	[36] = "Kung_Fu_RTP.bin",
	[37] = "Leisure_RTP.bin",
	[38] = "Lollipop_RTP.bin",
	[39] = "MiMix2_RTP.bin",
	[40] = "Mi_RTP.bin",
	[41] = "MiHouse_RTP.bin",
	[42] = "MiJazz_RTP.bin",
	[43] = "MiRemix_RTP.bin",
	[44] = "Mountain_Spring_RTP.bin",
	[45] = "Orange_RTP.bin",
	[46] = "WindChime_RTP.bin",
	[47] = "Space_Age_RTP.bin",
	[48] = "ToyRobot_RTP.bin",
	[49] = "Vigor_RTP.bin",
	[50] = "Bottle_RTP.bin",
	[51] = "Bubble_RTP.bin",
	[52] = "Bullfrog_RTP.bin",
	[53] = "Burst_RTP.bin",
	[54] = "Chirp_RTP.bin",
	[55] = "Clank_RTP.bin",
	[56] = "Crystal_RTP.bin",
	[57] = "FadeIn_RTP.bin",
	[58] = "FadeOut_RTP.bin",
	[59] = "Flute_RTP.bin",
	[60] = "Fresh_RTP.bin",
	[61] = "Frog_RTP.bin",
	[62] = "Guitar_RTP.bin",
	[63] = "Harp_RTP.bin",
	[64] = "IncomingMessage_RTP.bin",
	[65] = "MessageSent_RTP.bin",
	[66] = "Moment_RTP.bin",
	[67] = "NotificationXylophone_RTP.bin",
	[68] = "Potion_RTP.bin",
	[69] = "Radar_RTP.bin",
	[70] = "Spring_RTP.bin",
	[71] = "Swoosh_RTP.bin",
	[72] = "Gesture_UpSlide_RTP.bin",
	[73] = "FOD_Motion_Planet_RTP.bin",
	[74] = "Charge_Wire_RTP.bin",
	[75] = "Charge_Wireless_RTP.bin",
	[76] = "Unlock_Failed_RTP.bin",
	[77] = "FOD_Motion1_RTP.bin",
	[78] = "FOD_Motion2_RTP.bin",
	[79] = "FOD_Motion3_RTP.bin",
	[80] = "FOD_Motion4_RTP.bin",
	[81] = "FOD_Motion_Aurora_RTP.bin",
	[82] = "FaceID_Wrong2_RTP.bin",
	[83] = "uninstall_animation_rtp.bin",
	[84] = "uninstall_dialog_rtp.bin",
	[85] = "screenshot_rtp.bin",
	[86] = "lockscreen_camera_entry_rtp.bin",
	[87] = "launcher_edit_rtp.bin",
	[88] = "launcher_icon_selection_rtp.bin",
	[89] = "taskcard_remove_rtp.bin",
	[90] = "task_cleanall_rtp.bin",
	[91] = "new_iconfolder_rtp.bin",
	[92] = "notification_remove_rtp.bin",
	[93] = "notification_cleanall_rtp.bin",
	[94] = "notification_setting_rtp.bin",
	[95] = "game_turbo_rtp.bin",
	[96] = "NFC_card_rtp.bin",
	[97] = "wakeup_voice_assistant_rtp.bin",
	[98] = "NFC_card_slow_rtp.bin",
	[99] = "aw8697_rtp_1.bin",
	[100] = "aw8697_rtp_1.bin",
	[101] = "offline_countdown_RTP.bin",
	[102] = "scene_bomb_injury_RTP.bin",
	[103] = "scene_bomb_RTP.bin",
	[104] = "door_open_RTP.bin",
	[105] = "aw8697_rtp_1.bin",
	[106] = "scene_step_RTP.bin",
	[107] = "crawl_RTP.bin",
	[108] = "scope_on_RTP.bin",
	[109] = "scope_off_RTP.bin",
	[110] = "magazine_quick_RTP.bin",
	[111] = "grenade_RTP.bin",
	[112] = "scene_getshot_RTP.bin",
	[113] = "grenade_explosion_RTP.bin",
	[114] = "punch_RTP.bin",
	[115] = "pan_RTP.bin",
	[116] = "bandage_RTP.bin",
	[117] = "aw8697_rtp_1.bin",
	[118] = "scene_jump_RTP.bin",
	[119] = "vehicle_plane_RTP.bin",
	[120] = "scene_openparachute_RTP.bin",
	[121] = "scene_closeparachute_RTP.bin",
	[122] = "vehicle_collision_RTP.bin",
	[123] = "vehicle_buggy_RTP.bin",
	[124] = "vehicle_dacia_RTP.bin",
	[125] = "vehicle_moto_RTP.bin",
	[126] = "firearms_akm_RTP.bin",
	[127] = "firearms_m16a4_RTP.bin",
	[128] = "aw8697_rtp_1.bin",
	[129] = "firearms_awm_RTP.bin",
	[130] = "firearms_mini14_RTP.bin",
	[131] = "firearms_vss_RTP.bin",
	[132] = "firearms_qbz_RTP.bin",
	[133] = "firearms_ump9_RTP.bin",
	[134] = "firearms_dp28_RTP.bin",
	[135] = "firearms_s1897_RTP.bin",
	[136] = "aw8697_rtp_1.bin",
	[137] = "firearms_p18c_RTP.bin",
	[138] = "aw8697_rtp_1.bin",
	[139] = "aw8697_rtp_1.bin",
	[140] = "CFM_KillOne_RTP.bin",
	[141] = "CFM_Headshot_RTP.bin",
	[142] = "CFM_MultiKill_RTP.bin",
	[143] = "CFM_KillOne_Strong_RTP.bin",
	[144] = "CFM_Headshot_Strong_RTP.bin",
	[145] = "CFM_MultiKill_Strong_RTP.bin",
	[146] = "CFM_Weapon_Grenade_Explode_RTP.bin",
	[147] = "CFM_Weapon_Grenade_KillOne_RTP.bin",
	[148] = "CFM_ImpactFlesh_Normal_RTP.bin",
	[149] = "CFM_Weapon_C4_Installed_RTP.bin",
	[150] = "CFM_Hero_Appear_RTP.bin",
	[151] = "CFM_UI_Reward_OpenBox_RTP.bin",
	[152] = "CFM_UI_Reward_Task_RTP.bin",
	[153] = "CFM_Weapon_BLT_Shoot_RTP.bin",
	[154] = "Atlantis_RTP.bin",
	[155] = "DigitalUniverse_RTP.bin",
	[156] = "Reveries_RTP.bin",
	[157] = "FOD_Motion_Triang_RTP.bin",
	[158] = "FOD_Motion_Flare_RTP.bin",
	[159] = "FOD_Motion_Ripple_RTP.bin",
	[160] = "FOD_Motion_Spiral_RTP.bin",
	[161] = "gamebox_launch_rtp.bin",
	[162] = "Gesture_Back_Pull_RTP.bin",
	[163] = "Gesture_Back_Release_RTP.bin",
	[164] = "alert_rtp.bin",
	[165] = "feedback_negative_light_rtp.bin",
	[166] = "feedback_neutral_rtp.bin",
	[167] = "feedback_positive_rtp.bin",
	[168] = "fingerprint_record_rtp.bin",
	[169] = "lockdown_rtp.bin",
	[170] = "sliding_damping_rtp.bin",
	[171] = "todo_alldone_rtp.bin",
	[172] = "uninstall_animation_icon_rtp.bin",
	[173] = "signal_button_highlight_rtp.bin",
	[174] = "signal_button_negative_rtp.bin",
	[175] = "signal_button_rtp.bin",
	[176] = "signal_clock_high_rtp.bin",
	[177] = "signal_clock_rtp.bin",
	[178] = "signal_clock_unit_rtp.bin",
	[179] = "signal_inputbox_rtp.bin",
	[180] = "signal_key_high_rtp.bin",
	[181] = "signal_key_unit_rtp.bin",
	[182] = "signal_list_highlight_rtp.bin",
	[183] = "signal_list_rtp.bin",
	[184] = "signal_picker_rtp.bin",
	[185] = "signal_popup_rtp.bin",
	[186] = "signal_seekbar_rtp.bin",
	[187] = "signal_switch_rtp.bin",
	[188] = "signal_tab_rtp.bin",
	[189] = "signal_text_rtp.bin",
	[190] = "signal_transition_light_rtp.bin",
	[191] = "signal_transition_rtp.bin",
	[192] = "haptics_video_rtp.bin",
	[193] = "keyboard_clicky_down_rtp.bin",
	[194] = "keyboard_clicky_up_rtp.bin",
	[195] = "keyboard_linear_down_rtp.bin",
	[196] = "keyboard_linear_up_rtp.bin",
};

static inline const char *k16_rtp_name(unsigned int id)
{
	if (id >= sizeof(k16_rtp_files) / sizeof(k16_rtp_files[0]))
		return 0;
	return k16_rtp_files[id];
}

static inline unsigned int k16_strength(unsigned int magnitude)
{
	if (magnitude >= 0x7fff)
		return K16_MAX_GAIN;
	if (magnitude <= 0x3fff + 30 * 128)
		return 30;
	return (magnitude - 0x3fff) / 128;
}

static inline unsigned int k16_ram_ms(unsigned int id)
{
	return id == 4 ? 28 : 20;
}

/* Rely's three s16 FF_CUSTOM words: ID, seconds, total ms (not remainder).
 * AW86927 instead reports a fixed 30 s RTP timeout. Use the same bound for
 * AW8697 IDs past the end of pissarro's 175-entry vib_rtp_time array.
 */
static inline void k16_timing(short data[3], bool aw927)
{
	static const unsigned short first_ms[] = { 15000, 20000, 25000,
						  15000, 30000, 25000 };
	unsigned int id = data[0];

	if (id < K16_RTP_FIRST) {
		data[1] = 0;
		data[2] = k16_ram_ms(id);
	} else if (aw927 || id >= 175) {
		data[1] = K16_RTP_MAX_MS / 1000;
		data[2] = 0;
	} else {
		data[2] = id < 16 ? first_ms[id - K16_RTP_FIRST] : 20000;
		data[1] = data[2] / 1000;
	}
}

static inline unsigned int k16_be16(const unsigned char *p)
{
	return (p[0] << 8) | p[1];
}

/* BE16 checksum, BE16 FIFO size/RAM base, version, then inclusive
 * BE16 start/end addresses. The first start encodes the directory size.
 * Return the base, or zero for an image that must not reach the chip.
 */
static inline unsigned int k16_ram_base(const unsigned char *p, size_t len,
					bool aw927)
{
	unsigned int limit = aw927 ? 0x2000 : 0x10000;
	unsigned int sum = 0, base, first, start, end, i;

	if (len < 5 + 4 * K16_LOOP_WAVE || len > limit + 4)
		return 0;
	base = k16_be16(p + 2);
	if (base < 4 || base + len - 4 > limit ||
	    (aw927 && base - base / 4 > 0xfff))
		return 0;
	for (i = 2; i < len; i++)
		sum += p[i];
	if ((sum & 0xffff) != k16_be16(p))
		return 0;
	first = k16_be16(p + 5);
	if (first < base + 1 + 4 * K16_LOOP_WAVE ||
	    (first - base - 1) % 4 || first >= base + len - 4)
		return 0;
	for (i = 5; i < 5 + 4 * K16_LOOP_WAVE; i += 4) {
		start = k16_be16(p + i);
		end = k16_be16(p + i + 2);
		if (start < first || end < start || end >= base + len - 4)
			return 0;
	}
	return base;
}

/* Contiguous BASEADDR and FIFO AE/AF fields. AW86927 packs both high
 * nibbles into RTPCFG3 and asserts almost-empty at half, not a quarter.
 */
static inline unsigned int k16_fifo_config(unsigned char out[6],
					    unsigned int base, bool aw927)
{
	unsigned int ae = base / (aw927 ? 2 : 4);
	unsigned int af = base - base / 4;
	unsigned int n = 2;

	out[0] = base >> 8;
	out[1] = base;
	if (aw927) {
		out[n++] = ((ae >> 8) << 4) | (af >> 8);
		out[n++] = ae;
	} else {
		out[n++] = ae >> 8;
		out[n++] = ae;
		out[n++] = af >> 8;
	}
	out[n++] = af;
	return n;
}

#endif
