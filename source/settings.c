#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "settings.h"

#define SETTINGS_PATH "sdmc:/3ds/3danmu/settings.txt"
#define CONFIG_PATH   "sdmc:/3ds/BiliCTR/config.ini"
#define CONFIG_LEGACY "sdmc:/3ds/BiliCTR/config.cfg"
#define MAX_ENTRIES 32
#define KEY_MAX     24
#define MAX_STR_ENTRIES 16
#define STR_VAL_MAX 256

static struct { char key[KEY_MAX]; int val; } s_ent[MAX_ENTRIES];
static int s_n = 0;
static struct { char key[KEY_MAX]; char val[STR_VAL_MAX]; } s_str[MAX_STR_ENTRIES];
static int s_sn = 0;
static int s_loaded = 0;
static int s_dirty_int = 0;
static int s_dirty_str = 0;

static int find(const char *key) {
	for (int i = 0; i < s_n; i++)
		if (!strcmp(s_ent[i].key, key)) return i;
	return -1;
}

static int find_str(const char *key) {
	for (int i = 0; i < s_sn; i++)
		if (!strcmp(s_str[i].key, key)) return i;
	return -1;
}

static void load_int_file(void) {
	FILE *f = fopen(SETTINGS_PATH, "r");
	if (!f) return;
	char line[64];
	while (fgets(line, sizeof(line), f)) {
		char *eq = strchr(line, '=');
		if (!eq || eq == line) continue;
		*eq = 0;
		char *k = line;
		int v = atoi(eq + 1);
		size_t kl = strlen(k);
		if (kl == 0 || kl >= KEY_MAX) continue;
		if (s_n < MAX_ENTRIES && find(k) < 0) {
			snprintf(s_ent[s_n].key, KEY_MAX, "%s", k);
			s_ent[s_n].val = v;
			s_n++;
		}
	}
	fclose(f);
}

static void load_cfg_file(void) {
	FILE *f = fopen(CONFIG_PATH, "r");
	if (!f) f = fopen(CONFIG_LEGACY, "r");
	if (!f) return;
	char line[320];
	while (fgets(line, sizeof(line), f)) {
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
		                   line[len - 1] == ' ' || line[len - 1] == '\t'))
			line[--len] = 0;
		if (line[0] == 0 || line[0] == '#' || line[0] == ';') continue;
		char *eq = strchr(line, '=');
		if (!eq || eq == line) continue;
		*eq = 0;
		char *k = line;
		char *v = eq + 1;
		size_t kl = strlen(k);
		if (kl == 0 || kl >= KEY_MAX) continue;
		if (s_sn < MAX_STR_ENTRIES && find_str(k) < 0) {
			snprintf(s_str[s_sn].key, KEY_MAX, "%s", k);
			snprintf(s_str[s_sn].val, STR_VAL_MAX, "%s", v);
			s_sn++;
		}
	}
	fclose(f);
}

void settings_init(void) {
	s_loaded = 1;
	load_int_file();
	load_cfg_file();
	int anf = find_str("auto_next_fav");
	if (anf >= 0) {
		int v = atoi(s_str[anf].val) != 0 ? 1 : 0;
		int ei = find("auto_next_fav");
		if (ei >= 0) s_ent[ei].val = v;
		else if (s_n < MAX_ENTRIES) {
			snprintf(s_ent[s_n].key, KEY_MAX, "auto_next_fav");
			s_ent[s_n].val = v;
			s_n++;
		}
	}
	printf("settings: %d int, %d str loaded\n", s_n, s_sn);
}

int settings_get(const char *key, int def) {
	int i = find(key);
	return (i >= 0) ? s_ent[i].val : def;
}

static void save(void) {
	mkdir("sdmc:/3ds", 0777);
	mkdir("sdmc:/3ds/3danmu", 0777);
	FILE *f = fopen(SETTINGS_PATH, "w");
	if (!f) { printf("settings: save failed\n"); return; }
	for (int i = 0; i < s_n; i++)
		fprintf(f, "%s=%d\n", s_ent[i].key, s_ent[i].val);
	fclose(f);
}

static void set_str_mem(const char *key, const char *val) {
	if (!s_loaded || !key) return;
	const char *v = val ? val : "";
	int i = find_str(key);
	if (i >= 0) {
		if (!strcmp(s_str[i].val, v)) return;
		snprintf(s_str[i].val, STR_VAL_MAX, "%s", v);
	} else {
		if (s_sn >= MAX_STR_ENTRIES || strlen(key) >= KEY_MAX) return;
		snprintf(s_str[s_sn].key, KEY_MAX, "%s", key);
		snprintf(s_str[s_sn].val, STR_VAL_MAX, "%s", v);
		s_sn++;
	}
	s_dirty_str = 1;
}

void settings_set_deferred(const char *key, int val) {
	if (!s_loaded || !key) return;
	int i = find(key);
	if (i >= 0) {
		if (s_ent[i].val == val) return;
		s_ent[i].val = val;
	} else {
		if (s_n >= MAX_ENTRIES || strlen(key) >= KEY_MAX) return;
		snprintf(s_ent[s_n].key, KEY_MAX, "%s", key);
		s_ent[s_n].val = val;
		s_n++;
	}
	s_dirty_int = 1;
	if (!strcmp(key, "auto_next_fav"))
		set_str_mem("auto_next_fav", val ? "1" : "0");
}

static void save_cfg(void);

void settings_flush(void) {
	if (!s_loaded) return;
	if (s_dirty_int) {
		save();
		s_dirty_int = 0;
	}
	if (s_dirty_str) {
		save_cfg();
		s_dirty_str = 0;
	}
}

void settings_set(const char *key, int val) {
	settings_set_deferred(key, val);
	settings_flush();
}

void settings_get_str(const char *key, char *out, size_t outlen) {
	if (!out || outlen == 0) return;
	out[0] = 0;
	int i = find_str(key);
	if (i >= 0) snprintf(out, outlen, "%s", s_str[i].val);
}

static void save_cfg(void) {
	mkdir("sdmc:/3ds", 0777);
	mkdir("sdmc:/3ds/BiliCTR", 0777);
	FILE *f = fopen(CONFIG_PATH, "w");
	if (!f) { printf("config: save failed\n"); return; }
	for (int i = 0; i < s_sn; i++)
		fprintf(f, "%s=%s\n", s_str[i].key, s_str[i].val);
	fclose(f);
}

void settings_set_str(const char *key, const char *val) {
	if (!s_loaded || !key) return;
	const char *v = val ? val : "";
	int i = find_str(key);
	if (i >= 0) {
		if (!strcmp(s_str[i].val, v)) return;
		snprintf(s_str[i].val, STR_VAL_MAX, "%s", v);
	} else {
		if (s_sn >= MAX_STR_ENTRIES || strlen(key) >= KEY_MAX) return;
		snprintf(s_str[s_sn].key, KEY_MAX, "%s", key);
		snprintf(s_str[s_sn].val, STR_VAL_MAX, "%s", v);
		s_sn++;
	}
	save_cfg();
}
