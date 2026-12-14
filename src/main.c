#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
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
#define MAX_TRACKS 128
#define TITLE_MAX 64

struct track {
	char title[TITLE_MAX];
	char path[256];
};

struct app_state {
	struct track tracks[MAX_TRACKS];
	uint32_t track_count;
	uint32_t selected;
	uint32_t scroll;
	bool running;
	bool playing;
};

static bool has_audio_extension(const char *name)
{
	const char *dot = strrchr(name, '.');
	if (dot == NULL)
		return false;
	return strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".wav") == 0;
}

static void copy_title(char *out, size_t out_size, const char *name)
{
	const char *dot = strrchr(name, '.');
	size_t length = dot != NULL ? (size_t)(dot - name) : strlen(name);
	if (length >= out_size)
		length = out_size - 1;
	memcpy(out, name, length);
	out[length] = '\0';
}

static void scan_music(struct app_state *state, const char *directory)
{
	DIR *dir = opendir(directory);
	if (dir == NULL) {
		xsdk_log_write("xmusic360: unable to open %s", directory);
		return;
	}

	struct dirent *entry;
	while (state->track_count < MAX_TRACKS && (entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.' || !has_audio_extension(entry->d_name))
			continue;

		struct track *track = &state->tracks[state->track_count++];
		copy_title(track->title, sizeof track->title, entry->d_name);
		(void)snprintf(track->path, sizeof track->path, "%s/%s", directory, entry->d_name);
	}
	closedir(dir);
	xsdk_log_write("xmusic360: found %u local tracks in %s", (unsigned)state->track_count, directory);
}

static void draw_screen(uint32_t width, uint32_t height, const struct app_state *state)
{
	(void)width;
	(void)height;
	xsdk_gpu_set_target(width, height);
	xsdk_text_draw(48, 36, 2, 0xFF63D471, "XMUSIC 360");
	xsdk_text_draw(48, 84, 1, 0xFFB8C0C8, "OFFLINE MUSIC PLAYER");
	xsdk_text_draw(48, 132, 1, 0xFF7F8B96, "HDD:/MUSIC  |  USB MUSIC FOLDERS");

	if (state->track_count == 0) {
		xsdk_text_draw(72, 220, 1, 0xFFFFFFFF, "No MP3 or WAV files found.");
		xsdk_text_draw(72, 258, 1, 0xFFB8C0C8, "Create hdd:/Music or connect a USB music folder.");
	} else {
		const uint32_t visible = 18;
		for (uint32_t row = 0; row < visible; ++row) {
			const uint32_t index = state->scroll + row;
			if (index >= state->track_count)
				break;
			const uint32_t colour = index == state->selected ? 0xFF63D471 : 0xFFFFFFFF;
			char line[96];
			(void)snprintf(line, sizeof line, "%c %02u  %s", index == state->selected ? '>' : ' ',
				(unsigned)(index + 1), state->tracks[index].title);
			xsdk_text_draw(72, 190 + row * 26, 1, colour, line);
		}
	}

	const char *status = state->playing ? "PLAYING  (decoder milestone pending)" : "READY";
	xsdk_text_draw(48, height - 76, 1, 0xFFB8C0C8, status);
	xsdk_text_draw(48, height - 48, 1, 0xFF7F8B96, "A: select    B: back    D-pad: browse");
}

static void move_selection(struct app_state *state, int32_t delta)
{
	if (state->track_count == 0)
		return;
	int32_t next = (int32_t)state->selected + delta;
	if (next < 0)
		next = 0;
	if ((uint32_t)next >= state->track_count)
		next = (int32_t)state->track_count - 1;
	state->selected = (uint32_t)next;
	if (state->selected < state->scroll)
		state->scroll = state->selected;
	if (state->selected >= state->scroll + 18)
		state->scroll = state->selected - 17;
}

static void handle_input(struct app_state *state, const INPUT_STATE *input)
{
	const uint16_t buttons = input->gamepad.buttons;
	if ((buttons & INPUT_GAMEPAD_BACK) != 0) {
		state->running = false;
		return;
	}
	if ((buttons & INPUT_GAMEPAD_DPAD_UP) != 0)
		move_selection(state, -1);
	if ((buttons & INPUT_GAMEPAD_DPAD_DOWN) != 0)
		move_selection(state, 1);
	if ((buttons & INPUT_GAMEPAD_A) != 0 && state->track_count != 0) {
		state->playing = true;
		xsdk_log_write("xmusic360: selected %s", state->tracks[state->selected].path);
	}
}

static void run(uint32_t width, uint32_t height, struct app_state *state)
{
	while (state->running) {
		INPUT_STATE input = { 0 };
		if (XamInputGetState(0, 0, &input) == ERROR_SUCCESS)
			handle_input(state, &input);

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
	scan_music(&state, "hdd:/Music");
	if (state.track_count == 0)
		scan_music(&state, "usb:/Music");
	run(width, height, &state);

	xsdk_present_close();
	xsdk_text_close();
	status = xsdk_gpu_close();
	xsdk_log_write("xmusic360: stopped with status 0x%08X", (unsigned)status);
	return 0;
}
