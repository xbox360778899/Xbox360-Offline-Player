#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/splash.h"
#include "xsdk/text.h"

#define SPLASH_MS 1200
#define FRAME_TIMEOUT_MS 5000
#define DISPLAY_BUFFERS 2
#define SWAP_INTERVAL 1
#define MAX_ENTRIES 128
#define NAME_MAXIMUM 64
#define PATH_MAXIMUM 256
#define VISIBLE_ROWS 18
#define ROOT_COUNT 10

static const char *const ROOTS[ROOT_COUNT] = {
	"hdd:/Music", "hdd:/", "usb:/Music", "usb:/", "usb0:/Music",
	"usb0:/", "usb1:/Music", "usb1:/", "usb2:/Music", "usb2:/"
};

enum entry_kind { ENTRY_FOLDER, ENTRY_AUDIO };

struct browser_entry {
	char name[NAME_MAXIMUM];
	enum entry_kind kind;
};

struct app_state {
	struct browser_entry entries[MAX_ENTRIES];
	uint32_t entry_count;
	uint32_t selected;
	uint32_t scroll;
	uint32_t root_index;
	char current_path[PATH_MAXIMUM];
	char message[96];
	uint16_t previous_buttons;
	bool running;
	bool playing;
};

static bool is_audio_file(const char *name)
{
	const char *dot = strrchr(name, '.');
	if (dot == NULL)
		return false;
	return strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".wav") == 0;
}

static void set_message(struct app_state *state, const char *message)
{
	(void)snprintf(state->message, sizeof state->message, "%s", message);
}

static void copy_name(char *out, size_t out_size, const char *name)
{
	if (out_size == 0)
		return;
	const size_t length = strlen(name) < out_size - 1 ? strlen(name) : out_size - 1;
	memcpy(out, name, length);
	out[length] = '\0';
}

static bool join_path(char *out, size_t out_size, const char *directory, const char *name)
{
	const size_t directory_length = strlen(directory);
	const size_t name_length = strlen(name);
	if (directory_length + 1 + name_length + 1 > out_size)
		return false;
	memcpy(out, directory, directory_length);
	out[directory_length] = '/';
	memcpy(out + directory_length + 1, name, name_length);
	out[directory_length + 1 + name_length] = '\0';
	return true;
}

static int compare_entries(const void *left, const void *right)
{
	const struct browser_entry *a = left;
	const struct browser_entry *b = right;
	if (a->kind != b->kind)
		return a->kind == ENTRY_FOLDER ? -1 : 1;
	return strcasecmp(a->name, b->name);
}

static bool load_directory(struct app_state *state, const char *path, bool update_root)
{
	DIR *dir = opendir(path);
	if (dir == NULL) {
		char log_line[160];
		(void)snprintf(log_line, sizeof log_line, "xmusic360: checked %s: errno=%d", path, errno);
		xsdk_log_write("%s", log_line);
		return false;
	}

	struct browser_entry loaded[MAX_ENTRIES];
	uint32_t count = 0;
	struct dirent *entry;
	while (count < MAX_ENTRIES && (entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.' || (entry->d_type != DT_DIR && !is_audio_file(entry->d_name)))
			continue;
		copy_name(loaded[count].name, sizeof loaded[count].name, entry->d_name);
		loaded[count].kind = entry->d_type == DT_DIR ? ENTRY_FOLDER : ENTRY_AUDIO;
		count++;
	}
	closedir(dir);

	if (update_root) {
		for (uint32_t i = 0; i < ROOT_COUNT; ++i) {
			if (strcasecmp(path, ROOTS[i]) == 0) {
				state->root_index = i;
				break;
			}
		}
	}
	(void)snprintf(state->current_path, sizeof state->current_path, "%s", path);
	memcpy(state->entries, loaded, count * sizeof loaded[0]);
	state->entry_count = count;
	state->selected = 0;
	state->scroll = 0;
	(void)snprintf(state->message, sizeof state->message, "Checked %s: %u entries", path, (unsigned)count);
	xsdk_log_write("xmusic360: checked %s: opened, %u entries", path, (unsigned)count);
	qsort(state->entries, state->entry_count, sizeof state->entries[0], compare_entries);
	return true;
}

static void find_initial_directory(struct app_state *state)
{
	bool chosen = false;
	for (uint32_t i = 0; i < ROOT_COUNT; ++i) {
		DIR *dir = opendir(ROOTS[i]);
		if (dir == NULL) {
			xsdk_log_write("xmusic360: checked %s: errno=%d", ROOTS[i], errno);
			continue;
		}
		bool has_entries = false;
		struct dirent *entry;
		while ((entry = readdir(dir)) != NULL) {
			if (entry->d_name[0] != '.' && (entry->d_type == DT_DIR || is_audio_file(entry->d_name))) {
				has_entries = true;
				break;
			}
		}
		closedir(dir);
		xsdk_log_write("xmusic360: checked %s: opened, usable=%s", ROOTS[i], has_entries ? "yes" : "no");
		if (!chosen && has_entries) {
			(void)load_directory(state, ROOTS[i], true);
			chosen = true;
		}
	}
	if (!chosen) {
		(void)snprintf(state->current_path, sizeof state->current_path, "%s", ROOTS[0]);
		set_message(state, "No folders or MP3/WAV files found; see log");
	}
}

static bool enter_selected(struct app_state *state)
{
	if (state->selected >= state->entry_count)
		return false;
	const struct browser_entry *entry = &state->entries[state->selected];
	char next_path[PATH_MAXIMUM];
	if (!join_path(next_path, sizeof next_path, state->current_path, entry->name)) {
		set_message(state, "Path is too long");
		return false;
	}
	if (entry->kind == ENTRY_FOLDER)
		return load_directory(state, next_path, false);
	state->playing = true;
	(void)snprintf(state->message, sizeof state->message, "Selected %s", entry->name);
	xsdk_log_write("xmusic360: selected audio %s", next_path);
	return true;
}

static bool go_parent(struct app_state *state)
{
	char parent[PATH_MAXIMUM];
	(void)snprintf(parent, sizeof parent, "%s", state->current_path);
	char *slash = strrchr(parent, '/');
	const char *colon = strchr(parent, ':');
	if (slash == NULL || colon == NULL || slash == colon + 1)
		return false;
	*slash = '\0';
	return load_directory(state, parent, false);
}

static void move_selection(struct app_state *state, int32_t delta)
{
	if (state->entry_count == 0)
		return;
	int32_t next = (int32_t)state->selected + delta;
	if (next < 0)
		next = 0;
	if ((uint32_t)next >= state->entry_count)
		next = (int32_t)state->entry_count - 1;
	state->selected = (uint32_t)next;
	if (state->selected < state->scroll)
		state->scroll = state->selected;
	if (state->selected >= state->scroll + VISIBLE_ROWS)
		state->scroll = state->selected - VISIBLE_ROWS + 1;
}

static void switch_root(struct app_state *state, int32_t delta)
{
	int32_t next = (int32_t)state->root_index + delta;
	if (next < 0)
		next = ROOT_COUNT - 1;
	if (next >= ROOT_COUNT)
		next = 0;
	(void)load_directory(state, ROOTS[next], true);
}

static void draw_screen(uint32_t width, uint32_t height, const struct app_state *state)
{
	xsdk_gpu_set_target(width, height);
	xsdk_text_draw(48, 30, 2, 0xFF63D471, "XMUSIC 360");
	xsdk_text_draw(48, 76, 1, 0xFFB8C0C8, "OFFLINE MUSIC PLAYER");
	xsdk_text_draw(48, 112, 1, 0xFF7F8B96, state->current_path);
	if (state->entry_count == 0) {
		xsdk_text_draw(72, 220, 1, 0xFFFFFFFF, "No folders or MP3/WAV files found.");
		xsdk_text_draw(72, 258, 1, 0xFFB8C0C8, "USB paths checked; see the XMusic log for errno values.");
	} else {
		for (uint32_t row = 0; row < VISIBLE_ROWS; ++row) {
			const uint32_t index = state->scroll + row;
			if (index >= state->entry_count)
				break;
			char line[104];
			const struct browser_entry *entry = &state->entries[index];
			const char marker = index == state->selected ? '>' : ' ';
			const char kind = entry->kind == ENTRY_FOLDER ? '[' : ' ';
			(void)snprintf(line, sizeof line, "%c %c %-2u %s%s", marker, kind, (unsigned)(index + 1),
				entry->name, entry->kind == ENTRY_FOLDER ? "]" : "");
			xsdk_text_draw(72, 150 + row * 26, 1, index == state->selected ? 0xFF63D471 : 0xFFFFFFFF, line);
		}
	}
	xsdk_text_draw(48, height - 94, 1, 0xFFB8C0C8, state->message);
	xsdk_text_draw(48, height - 66, 1, state->playing ? 0xFF63D471 : 0xFFB8C0C8,
		state->playing ? "SELECTED (audio decoder is next)" : "READY");
	xsdk_text_draw(48, height - 38, 1, 0xFF7F8B96, "A: open/select  B: back  D-pad: browse  Left/Right: drive");
}

static bool read_any_controller(INPUT_STATE *input, uint32_t *slot)
{
	for (uint32_t user = 0; user < 4; ++user) {
		INPUT_STATE candidate = { 0 };
		if (XamInputGetState(user, 0, &candidate) == ERROR_SUCCESS) {
			*input = candidate;
			*slot = user;
			return true;
		}
	}
	return false;
}

static void handle_input(struct app_state *state, const INPUT_STATE *input, uint32_t slot)
{
	const uint16_t buttons = input->gamepad.buttons;
	const uint16_t pressed = buttons & (uint16_t)~state->previous_buttons;
	state->previous_buttons = buttons;
	if (pressed == 0)
		return;
	xsdk_log_write("xmusic360: controller slot %u buttons 0x%04X", (unsigned)slot, (unsigned)pressed);
	if ((pressed & INPUT_GAMEPAD_BACK) != 0) {
		if (!go_parent(state))
			state->running = false;
		return;
	}
	if ((pressed & INPUT_GAMEPAD_DPAD_UP) != 0)
		move_selection(state, -1);
	if ((pressed & INPUT_GAMEPAD_DPAD_DOWN) != 0)
		move_selection(state, 1);
	if ((pressed & INPUT_GAMEPAD_DPAD_LEFT) != 0)
		switch_root(state, -1);
	if ((pressed & INPUT_GAMEPAD_DPAD_RIGHT) != 0)
		switch_root(state, 1);
	if ((pressed & INPUT_GAMEPAD_A) != 0)
		(void)enter_selected(state);
}

static void run(uint32_t width, uint32_t height, struct app_state *state)
{
	while (state->running) {
		INPUT_STATE input = { 0 };
		uint32_t slot = 0;
		if (read_any_controller(&input, &slot))
			handle_input(state, &input, slot);
		else
			state->previous_buttons = 0;

		uint32_t address = 0;
		const NTSTATUS status = xsdk_present_begin(&address, FRAME_TIMEOUT_MS);
		if (!NT_SUCCESS(status)) {
			xsdk_log_write("xmusic360: present begin failed: 0x%08X", (unsigned)status);
			break;
		}
		draw_screen(width, height, state);
		xsdk_gpu_resolve(address, width, height, 0xFF101418);
		xsdk_present_end();
	}
}

int main(void)
{
	xsdk_log_write("xmusic360: starting XMusic 360");
	(void)xsdk_splash_show(SPLASH_MS);
	NTSTATUS status = xsdk_gpu_open();
	if (!NT_SUCCESS(status))
		return 1;
	status = xsdk_text_open();
	if (!NT_SUCCESS(status)) {
		xsdk_gpu_close();
		return 1;
	}
	uint32_t width = 0;
	uint32_t height = 0;
	status = xsdk_present_open(XSDK_DISPLAY_720P, DISPLAY_BUFFERS, SWAP_INTERVAL, &width, &height);
	if (!NT_SUCCESS(status)) {
		xsdk_text_close();
		xsdk_gpu_close();
		return 1;
	}
	struct app_state state = { .running = true };
	find_initial_directory(&state);
	run(width, height, &state);
	xsdk_present_close();
	xsdk_text_close();
	status = xsdk_gpu_close();
	xsdk_log_write("xmusic360: stopped with status 0x%08X", (unsigned)status);
	return 0;
}
