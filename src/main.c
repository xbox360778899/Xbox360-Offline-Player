#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "xsdk/audio.h"
#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/shader.h"
#include "xsdk/splash.h"
#include "xsdk/texture.h"
#include "xsdk/text.h"
#include "xsdk/thread.h"
#include "xsdk/xam.h"

#define MINIMP3_IMPLEMENTATION
#include "../third_party/minimp3/minimp3.h"
#define DR_WAV_IMPLEMENTATION
#include "../third_party/dr_wav/dr_wav.h"
#include "xmusic360_shaders.h"

#define SPLASH_MS 1200
#define FRAME_TIMEOUT_MS 5000
#define DISPLAY_BUFFERS 2
#define SWAP_INTERVAL 1
#define MAX_ENTRIES 128
#define NAME_MAXIMUM 64
#define PATH_MAXIMUM 256
#define VISIBLE_ROWS 18
#define ROOT_COUNT 10
#define FEED_WAIT_MS 100
#define FEEDER_STACK_BYTES (64 * 1024)
#define MP3_INPUT_BYTES 16384
#define RESAMPLE_BUFFER_SAMPLES 4096
#define UI_VERTEX_FLOATS 8
#define UI_RECT_VERTEX_COUNT 6
#define UI_RECT_BYTES (UI_VERTEX_FLOATS * UI_RECT_VERTEX_COUNT * sizeof(float))

static const char *const ROOTS[ROOT_COUNT] = {
	"hdd:/Music", "hdd:/", "usb:/Music", "usb:/", "usb0:/Music",
	"usb0:/", "usb1:/Music", "usb1:/", "usb2:/Music", "usb2:/"
};

enum entry_kind { ENTRY_FOLDER, ENTRY_AUDIO };

struct browser_entry {
	char name[NAME_MAXIMUM];
	enum entry_kind kind;
};

struct audio_player {
	HANDLE thread;
	volatile bool stop_requested;
	volatile bool has_file;
	volatile bool paused;
	volatile bool playing;
	volatile uint32_t generation;
	char requested_path[PATH_MAXIMUM];
};

// This memory is deliberately outside the feeder stack. The XSDK thread stack is
// small, while minimp3 state plus compressed/decoded/resampling buffers are not.
struct audio_work {
	mp3dec_t decoder;
	drwav wav;
	uint8_t compressed[MP3_INPUT_BYTES];
	int16_t decoded[MINIMP3_MAX_SAMPLES_PER_FRAME];
	int16_t source_left[RESAMPLE_BUFFER_SAMPLES];
	int16_t source_right[RESAMPLE_BUFFER_SAMPLES];
	float output[XSDK_AUDIO_FRAME_FLOATS];
	uint32_t queued_frames;
};

static struct audio_work audio_work;

struct ui_renderer {
	XsdkShader vertex;
	XsdkShader pixel;
	XsdkTexture white_texture;
	XsdkTexture logo_texture;
	XsdkSamplerState sampler;
	bool logo_loaded;
	volatile uint32_t *vertices;
};

static const XsdkVertexElement ui_layout[] = {
	{ .usage = XSDK_USAGE_POSITION, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 0 },
	{ .usage = XSDK_USAGE_COLOR, .format = XSDK_VERTEX_FLOAT4, .offset_bytes = 8 },
	{ .usage = XSDK_USAGE_TEXCOORD, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 24 },
};

static uint32_t ui_logo_pixels[256 * 256];

static void ui_close(struct ui_renderer *ui);

static uint16_t read_le16(const uint8_t *data)
{
	return (uint16_t)data[0] | (uint16_t)data[1] << 8;
}

static uint32_t read_le32(const uint8_t *data)
{
	return (uint32_t)data[0] | (uint32_t)data[1] << 8 |
		(uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static int32_t read_le32_signed(const uint8_t *data)
{
	return (int32_t)read_le32(data);
}

static bool load_logo_bmp(void)
{
	static const char *const paths[] = {
		"game:\\assets\\spotify_logo_256.bmp",
		"hdd:/Music/assets/spotify_logo_256.bmp",
		"usb:/assets/spotify_logo_256.bmp",
		"assets/spotify_logo_256.bmp",
	};
	static uint8_t row[256 * 3 + 4];
	for (uint32_t path_index = 0; path_index < sizeof paths / sizeof paths[0]; ++path_index) {
		FILE *file = fopen(paths[path_index], "rb");
		if (file == NULL)
			continue;
		uint8_t header[54];
		const bool header_ok = fread(header, 1, sizeof header, file) == sizeof header &&
			header[0] == 'B' && header[1] == 'M' && read_le32(header + 10) == 54 &&
			read_le32(header + 14) == 40 && read_le32_signed(header + 18) == 256 &&
			read_le32_signed(header + 22) == 256 && read_le16(header + 26) == 1 &&
			read_le16(header + 28) == 24 && read_le32(header + 30) == 0;
		if (!header_ok) {
			fclose(file);
			continue;
		}
		bool ok = true;
		for (int32_t y = 255; y >= 0 && ok; --y) {
			if (fread(row, 1, sizeof row, file) != sizeof row) {
				ok = false;
				break;
			}
			for (uint32_t x = 0; x < 256; ++x) {
				const uint8_t *const pixel = row + x * 3;
				ui_logo_pixels[(uint32_t)y * 256 + x] = 0xFF000000U |
					((uint32_t)pixel[2] << 16) | ((uint32_t)pixel[1] << 8) | pixel[0];
			}
		}
		fclose(file);
		if (ok)
			return true;
	}
	return false;
}

static bool ui_init(struct ui_renderer *ui)
{
	memset(ui, 0, sizeof *ui);
	ui->vertex.microcode = NULL;
	ui->pixel.microcode = NULL;
	NTSTATUS status = xsdk_shader_load(&ui->vertex, ui_vert.container, ui_vert.container_bytes);
	if (NT_SUCCESS(status))
		status = xsdk_shader_load(&ui->pixel, ui_frag.container, ui_frag.container_bytes);
	if (NT_SUCCESS(status))
		status = xsdk_shader_set_vertex_layout(&ui->vertex, ui_layout,
			sizeof ui_layout / sizeof ui_layout[0], (const uint32_t[]){ UI_VERTEX_FLOATS * sizeof(float) });
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("xmusic360: UI shader load failed: 0x%08X", (unsigned)status);
		return false;
	}
	ui->vertices = xsdk_gpu_alloc(UI_RECT_BYTES);
	if (ui->vertices == NULL) {
		xsdk_log_write("xmusic360: UI vertex allocation failed");
		xsdk_shader_free(&ui->pixel);
		xsdk_shader_free(&ui->vertex);
		return false;
	}
	static const uint32_t white = 0xFFFFFFFFU;
	status = xsdk_texture_create(&ui->white_texture, XSDK_FORMAT_A8R8G8B8, 1, 1, 1, true);
	if (NT_SUCCESS(status)) {
		xsdk_texture_upload(&ui->white_texture, 0, &white, sizeof white);
		xsdk_gpu_invalidate(ui->white_texture.address, ui->white_texture.size_bytes);
	}
	if (NT_SUCCESS(status)) {
		const XsdkSampler sampler = {
			.mag_filter = XSDK_FILTER_LINEAR, .min_filter = XSDK_FILTER_LINEAR,
			.mip_filter = XSDK_FILTER_POINT, .address_u = XSDK_ADDRESS_CLAMP,
			.address_v = XSDK_ADDRESS_CLAMP,
		};
		xsdk_texture_sampler_state(&ui->sampler, &sampler);
		ui->logo_loaded = load_logo_bmp();
		if (ui->logo_loaded) {
			status = xsdk_texture_create(&ui->logo_texture, XSDK_FORMAT_A8R8G8B8, 256, 256, 1, true);
			if (NT_SUCCESS(status)) {
				xsdk_texture_upload(&ui->logo_texture, 0, ui_logo_pixels, 256 * sizeof(uint32_t));
				xsdk_gpu_invalidate(ui->logo_texture.address, ui->logo_texture.size_bytes);
			} else {
				ui->logo_loaded = false;
			}
		}
	}
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("xmusic360: UI texture setup failed: 0x%08X", (unsigned)status);
		ui_close(ui);
		return false;
	}
	return true;
}

static void ui_close(struct ui_renderer *ui)
{
	if (ui->vertices != NULL)
		xsdk_gpu_free(ui->vertices);
	if (ui->logo_loaded)
		xsdk_texture_free(&ui->logo_texture);
	if (ui->white_texture.texels != NULL)
		xsdk_texture_free(&ui->white_texture);
	xsdk_shader_free(&ui->pixel);
	xsdk_shader_free(&ui->vertex);
	memset(ui, 0, sizeof *ui);
}

static void ui_rect(struct ui_renderer *ui, float x, float y, float width, float height,
	float red, float green, float blue, float alpha, uint32_t screen_width, uint32_t screen_height)
{
	const float left = x * 2.0f / (float)screen_width - 1.0f;
	const float right = (x + width) * 2.0f / (float)screen_width - 1.0f;
	const float top = 1.0f - y * 2.0f / (float)screen_height;
	const float bottom = 1.0f - (y + height) * 2.0f / (float)screen_height;
	const float vertices[UI_RECT_VERTEX_COUNT][UI_VERTEX_FLOATS] = {
			{ left, top, red, green, blue, alpha, 0.0f, 0.0f }, { right, top, red, green, blue, alpha, 1.0f, 0.0f },
			{ left, bottom, red, green, blue, alpha, 0.0f, 1.0f }, { right, top, red, green, blue, alpha, 1.0f, 0.0f },
			{ right, bottom, red, green, blue, alpha, 1.0f, 1.0f }, { left, bottom, red, green, blue, alpha, 0.0f, 1.0f },
	};
	uint32_t words[UI_RECT_BYTES / sizeof(uint32_t)];
	memcpy(words, vertices, sizeof vertices);
	for (uint32_t i = 0; i < sizeof words / sizeof words[0]; ++i)
		ui->vertices[i] = words[i];
	xsdk_gpu_invalidate(xsdk_gpu_address(ui->vertices), UI_RECT_BYTES);
	xsdk_gpu_set_shaders(&ui->vertex, &ui->pixel);
	xsdk_built_shader_set_literals(&ui_vert);
	xsdk_built_shader_set_literals(&ui_frag);
	xsdk_gpu_set_texture(UI_FRAG_SAMPLER_0_0, &ui->white_texture, &ui->sampler);
	xsdk_gpu_set_vertices(0, xsdk_gpu_address(ui->vertices), UI_RECT_BYTES);
	xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, UI_RECT_VERTEX_COUNT);
}

static void ui_image(struct ui_renderer *ui, float x, float y, float width, float height,
	uint32_t screen_width, uint32_t screen_height)
{
	if (!ui->logo_loaded)
		return;
	const float left = x * 2.0f / (float)screen_width - 1.0f;
	const float right = (x + width) * 2.0f / (float)screen_width - 1.0f;
	const float top = 1.0f - y * 2.0f / (float)screen_height;
	const float bottom = 1.0f - (y + height) * 2.0f / (float)screen_height;
	const float vertices[UI_RECT_VERTEX_COUNT][UI_VERTEX_FLOATS] = {
		{ left, top, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f }, { right, top, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f },
		{ left, bottom, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 1.0f }, { right, top, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f },
		{ right, bottom, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f }, { left, bottom, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 1.0f },
	};
	uint32_t words[UI_RECT_BYTES / sizeof(uint32_t)];
	memcpy(words, vertices, sizeof vertices);
	for (uint32_t i = 0; i < sizeof words / sizeof words[0]; ++i)
		ui->vertices[i] = words[i];
	xsdk_gpu_invalidate(xsdk_gpu_address(ui->vertices), UI_RECT_BYTES);
	xsdk_gpu_set_shaders(&ui->vertex, &ui->pixel);
	xsdk_built_shader_set_literals(&ui_vert);
	xsdk_built_shader_set_literals(&ui_frag);
	xsdk_gpu_set_texture(UI_FRAG_SAMPLER_0_0, &ui->logo_texture, &ui->sampler);
	xsdk_gpu_set_vertices(0, xsdk_gpu_address(ui->vertices), UI_RECT_BYTES);
	xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, UI_RECT_VERTEX_COUNT);
}

struct app_state {
	struct browser_entry entries[MAX_ENTRIES];
	uint32_t entry_count;
	uint32_t selected;
	uint32_t scroll;
	uint32_t focus;
	uint32_t root_index;
	char current_path[PATH_MAXIMUM];
	char message[96];
	uint16_t previous_buttons;
	bool running;
	struct audio_player audio;
};

static bool is_audio_file(const char *name)
{
	const char *dot = strrchr(name, '.');
	if (dot == NULL)
		return false;
	return strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".wav") == 0;
}

static bool is_wav_file(const char *name)
{
	const char *dot = strrchr(name, '.');
	return dot != NULL && strcasecmp(dot, ".wav") == 0;
}

static void set_message(struct app_state *state, const char *message)
{
	(void)snprintf(state->message, sizeof state->message, "%s", message);
}

static void copy_name(char *out, size_t out_size, const char *name)
{
	if (out_size == 0)
		return;
	const size_t name_length = strlen(name);
	const size_t length = name_length < out_size - 1 ? name_length : out_size - 1;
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
		xsdk_log_write("xmusic360: checked %s: errno=%d", path, errno);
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

static bool queue_audio_frame(float *frame, const struct audio_player *player)
{
	for (;;) {
		if (__atomic_load_n(&player->stop_requested, __ATOMIC_ACQUIRE) ||
			__atomic_load_n(&player->paused, __ATOMIC_ACQUIRE) ||
			!__atomic_load_n(&player->has_file, __ATOMIC_ACQUIRE))
			return false;
		float *destination = NULL;
		const NTSTATUS status = xsdk_audio_next_frame(FEED_WAIT_MS, &destination);
		if (status == STATUS_IO_TIMEOUT)
			continue;
		if (!NT_SUCCESS(status))
			return false;
		memcpy(destination, frame, XSDK_AUDIO_FRAME_FLOATS * sizeof(float));
		xsdk_audio_queue_frame();
		if (__atomic_add_fetch(&audio_work.queued_frames, 1, __ATOMIC_RELAXED) == 1)
			xsdk_log_write("xmusic360: first converted PCM frame queued");
		// frames_ahead=1 and this yield keep the kernel audio worker scheduled;
		// never spin and fill the small system queue.
		(void)xsdk_thread_sleep(1);
		return true;
	}
}

static void consume_source(int16_t *left, int16_t *right, uint32_t *count, uint32_t amount)
{
	if (amount == 0)
		return;
	if (amount >= *count) {
		*count = 0;
		return;
	}
	memmove(left, left + amount, (*count - amount) * sizeof left[0]);
	memmove(right, right + amount, (*count - amount) * sizeof right[0]);
	*count -= amount;
}

static bool resample_and_queue(struct audio_player *player, int16_t *source_left, int16_t *source_right,
	uint32_t *source_count, double *source_position, double source_step, float *output,
	uint32_t *output_count)
{
	while (*source_count >= 2) {
		if (*output_count == XSDK_AUDIO_FRAME_SAMPLES) {
			if (!queue_audio_frame(output, player))
				return false;
			*output_count = 0;
		}
		const uint32_t index = (uint32_t)*source_position;
		if (index + 1 >= *source_count)
			break;
		const double fraction = *source_position - (double)index;
		const double left = (double)source_left[index] +
			((double)source_left[index + 1] - (double)source_left[index]) * fraction;
		const double right = (double)source_right[index] +
			((double)source_right[index + 1] - (double)source_right[index]) * fraction;
		const uint32_t sample = *output_count;
		// XSDK expects native big-endian PowerPC floats in channel-major order.
		output[XSDK_AUDIO_FRONT_LEFT * XSDK_AUDIO_FRAME_SAMPLES + sample] = (float)(left / 32768.0);
		output[XSDK_AUDIO_FRONT_RIGHT * XSDK_AUDIO_FRAME_SAMPLES + sample] = (float)(right / 32768.0);
		output[XSDK_AUDIO_CENTER * XSDK_AUDIO_FRAME_SAMPLES + sample] = 0.0f;
		output[XSDK_AUDIO_LOW_FREQUENCY * XSDK_AUDIO_FRAME_SAMPLES + sample] = 0.0f;
		output[XSDK_AUDIO_BACK_LEFT * XSDK_AUDIO_FRAME_SAMPLES + sample] = 0.0f;
		output[XSDK_AUDIO_BACK_RIGHT * XSDK_AUDIO_FRAME_SAMPLES + sample] = 0.0f;
		(*output_count)++;
		*source_position += source_step;
		const uint32_t consumed = (uint32_t)*source_position;
		if (consumed > 0) {
			consume_source(source_left, source_right, source_count, consumed);
			*source_position -= consumed;
		}
	}
	return true;
}

static uint32_t audio_feed(void *context)
{
	struct audio_player *player = context;
	uint32_t seen_generation = 0;
	FILE *file = NULL;
	bool wav_open = false;
	mp3dec_frame_info_t info;
	int compressed_bytes = 0;
	bool end_of_file = false;
	uint32_t source_count = 0;
	double source_position = 0.0;
	double source_step = 1.0;
	uint32_t output_count = 0;
	uint32_t decoded_frames = 0;
	struct audio_work *const work = &audio_work;

	for (;;) {
		if (__atomic_load_n(&player->stop_requested, __ATOMIC_ACQUIRE))
			break;
		const uint32_t generation = __atomic_load_n(&player->generation, __ATOMIC_ACQUIRE);
		if (generation != seen_generation) {
			if (file != NULL)
				fclose(file);
			if (wav_open) {
				drwav_uninit(&work->wav);
				wav_open = false;
			}
			file = NULL;
			compressed_bytes = 0;
			end_of_file = false;
			source_count = 0;
			source_position = 0.0;
			output_count = 0;
			mp3dec_init(&work->decoder);
			seen_generation = generation;
			if (__atomic_load_n(&player->has_file, __ATOMIC_ACQUIRE)) {
				if (is_wav_file(player->requested_path)) {
						wav_open = drwav_init_file(&work->wav, player->requested_path, NULL);
						if (!wav_open) {
							xsdk_log_write("xmusic360: dr_wav open failed for %s", player->requested_path);
						} else if (work->wav.channels < 1 || work->wav.channels > 2 ||
							work->wav.sampleRate == 0) {
							xsdk_log_write("xmusic360: unsupported WAV channels=%u rate=%u",
								(unsigned)work->wav.channels, (unsigned)work->wav.sampleRate);
							drwav_uninit(&work->wav);
							wav_open = false;
						}
						if (wav_open)
							xsdk_log_write("xmusic360: decoding WAV %s rate=%u channels=%u",
								player->requested_path, (unsigned)work->wav.sampleRate,
								(unsigned)work->wav.channels);
				} else {
						file = fopen(player->requested_path, "rb");
						if (file == NULL)
							xsdk_log_write("xmusic360: fopen failed for %s errno=%d", player->requested_path, errno);
						else
							xsdk_log_write("xmusic360: decoding %s", player->requested_path);
					}
				}
		}
		if ((file == NULL && !wav_open) || __atomic_load_n(&player->paused, __ATOMIC_ACQUIRE) ||
			!__atomic_load_n(&player->has_file, __ATOMIC_ACQUIRE)) {
			(void)xsdk_thread_sleep(10);
			continue;
		}
		if (wav_open) {
			const uint32_t available = RESAMPLE_BUFFER_SAMPLES - source_count;
			const uint32_t frames_to_read = available < MINIMP3_MAX_SAMPLES_PER_FRAME / 2 ?
				available : MINIMP3_MAX_SAMPLES_PER_FRAME / 2;
				const drwav_uint64 frames_read = drwav_read_pcm_frames_s16(&work->wav,
					frames_to_read, work->decoded);
				if (frames_read == 0) {
					drwav_uninit(&work->wav);
					wav_open = false;
					__atomic_store_n(&player->has_file, false, __ATOMIC_RELEASE);
					__atomic_store_n(&player->playing, false, __ATOMIC_RELEASE);
					continue;
				}
				if (frames_read > frames_to_read) {
					xsdk_log_write("xmusic360: invalid WAV decode frame count=%llu",
						(unsigned long long)frames_read);
					drwav_uninit(&work->wav);
					wav_open = false;
					__atomic_store_n(&player->has_file, false, __ATOMIC_RELEASE);
					__atomic_store_n(&player->playing, false, __ATOMIC_RELEASE);
					continue;
				}
				source_step = (double)work->wav.sampleRate / (double)XSDK_AUDIO_RATE_HZ;
				for (drwav_uint64 i = 0; i < frames_read; ++i) {
					const uint32_t index = source_count + (uint32_t)i;
					const int16_t left = work->decoded[i * work->wav.channels];
					work->source_left[index] = left;
					work->source_right[index] = work->wav.channels == 2 ?
						work->decoded[i * 2 + 1] : left;
				}
				source_count += (uint32_t)frames_read;
				(void)resample_and_queue(player, work->source_left, work->source_right, &source_count,
					&source_position, source_step, work->output, &output_count);
			continue;
		}
		while (compressed_bytes < (int)sizeof work->compressed && !end_of_file) {
			const size_t read = fread(work->compressed + compressed_bytes, 1,
				sizeof work->compressed - (size_t)compressed_bytes, file);
			compressed_bytes += (int)read;
			if (read == 0)
				end_of_file = true;
		}
		if (compressed_bytes == 0) {
			fclose(file);
			file = NULL;
			__atomic_store_n(&player->has_file, false, __ATOMIC_RELEASE);
			__atomic_store_n(&player->playing, false, __ATOMIC_RELEASE);
			continue;
		}
		memset(&info, 0, sizeof info);
		const int samples = mp3dec_decode_frame(&work->decoder, work->compressed, compressed_bytes,
			work->decoded, &info);
		if (info.frame_bytes > 0 && info.frame_bytes <= compressed_bytes) {
			memmove(work->compressed, work->compressed + info.frame_bytes,
				(size_t)(compressed_bytes - info.frame_bytes));
			compressed_bytes -= info.frame_bytes;
		}
		if (samples <= 0) {
			if (info.frame_bytes == 0 && compressed_bytes == (int)sizeof work->compressed) {
				xsdk_log_write("xmusic360: minimp3 made no progress; dropping one byte");
				memmove(work->compressed, work->compressed + 1, (size_t)(compressed_bytes - 1));
				compressed_bytes--;
			}
			if (end_of_file && info.frame_bytes == 0) {
				fclose(file);
				file = NULL;
				__atomic_store_n(&player->has_file, false, __ATOMIC_RELEASE);
				__atomic_store_n(&player->playing, false, __ATOMIC_RELEASE);
			}
			continue;
		}
		if (samples > MINIMP3_MAX_SAMPLES_PER_FRAME / 2 || info.channels < 1 || info.channels > 2 || info.hz <= 0) {
			xsdk_log_write("xmusic360: invalid minimp3 frame samples=%d channels=%d hz=%d",
				 samples, info.channels, info.hz);
			fclose(file);
			file = NULL;
			__atomic_store_n(&player->has_file, false, __ATOMIC_RELEASE);
			__atomic_store_n(&player->playing, false, __ATOMIC_RELEASE);
			continue;
		}
		decoded_frames++;
		if (decoded_frames == 1)
			xsdk_log_write("xmusic360: minimp3 first frame decoded, hz=%d channels=%d samples=%d",
				info.hz, info.channels, samples);
		const uint32_t channels = info.channels == 1 ? 1U : 2U;
		const double step = (double)info.hz / (double)XSDK_AUDIO_RATE_HZ;
		if (step <= 0.0)
			continue;
		if (source_count + (uint32_t)samples > RESAMPLE_BUFFER_SAMPLES)
			continue;
		for (int i = 0; i < samples; ++i) {
			const int16_t left = work->decoded[i * channels];
			work->source_left[source_count + (uint32_t)i] = left;
			work->source_right[source_count + (uint32_t)i] = channels == 2 ? work->decoded[i * 2 + 1] : left;
		}
		source_count += (uint32_t)samples;
		source_step = step;
		if (!resample_and_queue(player, work->source_left, work->source_right, &source_count, &source_position,
			 source_step, work->output, &output_count))
			continue;
	}
	if (file != NULL)
		fclose(file);
	if (wav_open)
		drwav_uninit(&work->wav);
	return 0;
}

static bool audio_start(struct audio_player *player, const char *path)
{
	(void)snprintf(player->requested_path, sizeof player->requested_path, "%s", path);
	__atomic_store_n(&audio_work.queued_frames, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&player->paused, false, __ATOMIC_RELEASE);
	__atomic_store_n(&player->has_file, true, __ATOMIC_RELEASE);
	__atomic_store_n(&player->playing, true, __ATOMIC_RELEASE);
	__atomic_add_fetch(&player->generation, 1, __ATOMIC_RELEASE);
	return true;
}

static void audio_toggle_pause(struct audio_player *player)
{
	if (__atomic_load_n(&player->has_file, __ATOMIC_ACQUIRE)) {
		const bool paused = __atomic_load_n(&player->paused, __ATOMIC_ACQUIRE);
		__atomic_store_n(&player->paused, !paused, __ATOMIC_RELEASE);
	}
}

static void audio_stop(struct audio_player *player)
{
	__atomic_store_n(&player->has_file, false, __ATOMIC_RELEASE);
	__atomic_store_n(&player->paused, false, __ATOMIC_RELEASE);
	__atomic_store_n(&player->playing, false, __ATOMIC_RELEASE);
	__atomic_add_fetch(&player->generation, 1, __ATOMIC_RELEASE);
}

static bool audio_init(struct audio_player *player)
{
	memset(player, 0, sizeof *player);
	// Keep only one frame ahead: the console audio system has a very small queue.
	const NTSTATUS status = xsdk_audio_open(1);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("xmusic360: xsdk_audio_open failed: 0x%08X", (unsigned)status);
		return false;
	}
	const NTSTATUS thread_status = xsdk_thread_create(&player->thread, FEEDER_STACK_BYTES, audio_feed, player);
	if (!NT_SUCCESS(thread_status)) {
		xsdk_log_write("xmusic360: audio feeder create failed: 0x%08X", (unsigned)thread_status);
		(void)xsdk_audio_close();
		return false;
	}
	return true;
}

static void audio_close(struct audio_player *player)
{
	if (player->thread == 0)
		return;
	__atomic_store_n(&player->stop_requested, true, __ATOMIC_RELEASE);
	(void)xsdk_audio_close();
	const int64_t timeout = -500000000;
	const NTSTATUS joined = NtWaitForSingleObjectEx(player->thread, USER_MODE, 0, &timeout);
	if (joined != STATUS_SUCCESS)
		xsdk_log_write("xmusic360: audio feeder did not end: 0x%08X", (unsigned)joined);
	(void)NtClose(player->thread);
	player->thread = 0;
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
		if (!is_audio_file(entry->name)) {
			set_message(state, "Unsupported audio format");
			return false;
	}
	if (__atomic_load_n(&state->audio.has_file, __ATOMIC_ACQUIRE) &&
		strcmp(state->audio.requested_path, next_path) == 0) {
		audio_toggle_pause(&state->audio);
		set_message(state, __atomic_load_n(&state->audio.paused, __ATOMIC_ACQUIRE) ? "Paused" : "Playing");
		} else {
			audio_start(&state->audio, next_path);
			set_message(state, is_wav_file(entry->name) ? "Playing selected WAV" : "Playing selected MP3");
		}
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

static void draw_screen(struct ui_renderer *ui, uint32_t width, uint32_t height,
const struct app_state *state)
{
// XAM owns the Guide surface. This title UI only shows a hint; it never
// pauses or stops audio and never attempts to draw into the Guide.
const bool guide_open = xsdk_system_ui_open();
const bool playing = __atomic_load_n(&state->audio.playing, __ATOMIC_ACQUIRE);
const bool paused = __atomic_load_n(&state->audio.paused, __ATOMIC_ACQUIRE);
const uint32_t sidebar_width = width > 900 ? 286 : 232;
const uint32_t header_height = 70;
const uint32_t player_height = 96;
const uint32_t content_left = sidebar_width + 34;
	const uint32_t content_right = width > 80 ? width - 34 : width;
	const uint32_t content_width = content_right > content_left ? content_right - content_left : 1;
	const uint32_t player_top = height > player_height ? height - player_height : 0;
	const uint32_t card_gap = 14;
	const uint32_t card_width = content_width > 330 ? (content_width - card_gap * 2) / 3 : content_width;

xsdk_gpu_set_target(width, height);
if (ui->vertices != NULL) {
ui_rect(ui, 0, 0, (float)width, (float)height, 0.035f, 0.035f, 0.04f, 1.0f, width, height);
ui_rect(ui, 0, 0, (float)sidebar_width, (float)height, 0.018f, 0.018f, 0.02f, 1.0f, width, height);
ui_rect(ui, (float)sidebar_width, 0, (float)(width - sidebar_width), (float)header_height,
0.055f, 0.055f, 0.06f, 1.0f, width, height);
ui_rect(ui, 0, (float)player_top, (float)width, (float)player_height,
0.055f, 0.055f, 0.06f, 1.0f, width, height);
ui_rect(ui, (float)sidebar_width, (float)header_height, 1, (float)(player_top - header_height),
0.12f, 0.12f, 0.13f, 1.0f, width, height);

		// Reference-inspired library cards, drawn with original XMusic 360 colors.
		const uint32_t card_y = 144;
ui_rect(ui, (float)content_left, (float)card_y, (float)card_width, 58,
0.08f, 0.13f, 0.09f, 1.0f, width, height);
if (content_width > card_width + card_gap) {
ui_rect(ui, (float)(content_left + card_width + card_gap), (float)card_y,
(float)card_width, 58, 0.07f, 0.09f, 0.14f, 1.0f, width, height);
ui_rect(ui, (float)(content_left + (card_width + card_gap) * 2), (float)card_y,
(float)card_width, 58, 0.13f, 0.09f, 0.07f, 1.0f, width, height);
}

const uint32_t list_top = 254;
for (uint32_t row = 0; row < VISIBLE_ROWS; ++row) {
const uint32_t index = state->scroll + row;
if (index >= state->entry_count)
break;
if (index == state->selected) {
ui_rect(ui, (float)content_left - 10, (float)(list_top + row * 25 - 4),
(float)content_width + 20, 25, 0.08f, 0.20f, 0.11f, 1.0f, width, height);
ui_rect(ui, (float)content_left - 10, (float)(list_top + row * 25 - 4),
4, 25, 0.39f, 0.83f, 0.44f, 1.0f, width, height);
}
}
ui_rect(ui, (float)content_left, 228, (float)content_width, 1,
0.16f, 0.16f, 0.17f, 1.0f, width, height);

// Persistent player bar and a simple original cover placeholder.
ui_rect(ui, 24, (float)player_top + 18, 58, 58, 0.12f, 0.20f, 0.14f, 1.0f, width, height);
ui_rect(ui, (float)(width / 2 - 20), (float)player_top + 17, 40, 40,
0.92f, 0.92f, 0.92f, 1.0f, width, height);
ui_rect(ui, (float)(width / 2 - 1), (float)player_top + 27, 3, 20,
0.04f, 0.04f, 0.04f, 1.0f, width, height);
ui_rect(ui, (float)content_left, (float)player_top + 78, (float)content_width, 4,
0.17f, 0.17f, 0.18f, 1.0f, width, height);
ui_rect(ui, (float)content_left, (float)player_top + 78,
playing ? (float)(content_width / 3) : 0, 4, 0.39f, 0.83f, 0.44f, 1.0f, width, height);
	}

	// Sidebar / brand.
	ui_image(ui, 24, 18, 48, 48, width, height);
	xsdk_text_draw(84, 25, 2, 0xFF63D471, "SPOTIFY");
xsdk_text_draw(28, 76, 1, 0xFF7F8B96, "YOUR LIBRARY");
xsdk_text_draw(36, 108, 1, 0xFFFFFFFF, "HOME");
xsdk_text_draw(36, 140, 1, 0xFF63D471, "LIBRARY");
xsdk_text_draw(36, 172, 1, 0xFFB8C0C8, "PLAYLISTS");
xsdk_text_draw(28, 220, 1, 0xFF7F8B96, "LOCAL FOLDERS");
xsdk_text_draw(36, 252, 1, 0xFFB8C0C8, "hdd:/Music");
xsdk_text_draw(36, 282, 1, 0xFFB8C0C8, "usb:/Music");
xsdk_text_draw(36, 312, 1, 0xFFB8C0C8, "usb0:/  usb1:/  usb2:/");
xsdk_text_draw(28, 358, 1, 0xFF7F8B96, "CONTROLS");
xsdk_text_draw(36, 390, 1, 0xFFB8C0C8, "A    Open / Play");
xsdk_text_draw(36, 420, 1, 0xFFB8C0C8, "B    Back / Stop");
xsdk_text_draw(36, 450, 1, 0xFFB8C0C8, "D-PAD  Navigate");

// Header and main library area.
xsdk_text_draw(content_left, 23, 1, 0xFFB8C0C8, "LOCAL MUSIC");
xsdk_text_draw(width > 500 ? width - 170 : content_left, 23, 1, 0xFF7F8B96, "OFFLINE MODE");
xsdk_text_draw(content_left, 84, 2, 0xFFFFFFFF, "Your Library");
xsdk_text_draw(content_left, 116, 1, 0xFF7F8B96, state->current_path);
xsdk_text_draw(content_left + 12, 158, 1, 0xFF63D471, "ALL TRACKS");
xsdk_text_draw(content_left + 12, 180, 1, 0xFFB8C0C8, "Browse local audio");
if (content_width > 330) {
xsdk_text_draw(content_left + card_width + card_gap + 12, 158, 1, 0xFF7DB7FF, "SOURCES");
xsdk_text_draw(content_left + card_width + card_gap + 12, 180, 1, 0xFFB8C0C8, "HDD + USB");
xsdk_text_draw(content_left + (card_width + card_gap) * 2 + 12, 158, 1, 0xFFF0B36B, "FORMAT");
xsdk_text_draw(content_left + (card_width + card_gap) * 2 + 12, 180, 1, 0xFFB8C0C8, "MP3 + WAV");
}
xsdk_text_draw(content_left, 218, 1, 0xFF7F8B96, "TRACK");
xsdk_text_draw(content_right > 180 ? content_right - 160 : content_left + 120, 218, 1, 0xFF7F8B96, "TYPE");
if (state->entry_count == 0) {
xsdk_text_draw(content_left, 282, 1, 0xFFFFFFFF, "No folders or MP3/WAV files found.");
xsdk_text_draw(content_left, 314, 1, 0xFFB8C0C8, "Connect a drive or create a local Music folder.");
} else {
for (uint32_t row = 0; row < VISIBLE_ROWS; ++row) {
const uint32_t index = state->scroll + row;
if (index >= state->entry_count)
break;
char line[104];
const struct browser_entry *entry = &state->entries[index];
(void)snprintf(line, sizeof line, "%s%s", entry->kind == ENTRY_FOLDER ? "[FOLDER] " : "        ", entry->name);
xsdk_text_draw(content_left, 254 + row * 25, 1,
index == state->selected ? 0xFFFFFFFF : 0xFFB8C0C8, line);
xsdk_text_draw(content_right > 180 ? content_right - 160 : content_left + 120,
254 + row * 25, 1, index == state->selected ? 0xFF63D471 : 0xFF7F8B96,
entry->kind == ENTRY_FOLDER ? "FOLDER" : "AUDIO");
}
}

// Player bar text and title status.
const char *playback = !playing ? "READY" : (paused ? "PAUSED" :
(is_wav_file(state->audio.requested_path) ? "PLAYING WAV" : "PLAYING MP3"));
xsdk_text_draw(94, player_top + 30, 1, playing ? 0xFF63D471 : 0xFFFFFFFF, playback);
xsdk_text_draw(94, player_top + 54, 1, 0xFF7F8B96,
playing ? state->audio.requested_path : "Select a track to start playback");
xsdk_text_draw(width / 2 - 72, player_top + 65, 1, 0xFFB8C0C8, "PREV   PLAY/PAUSE   NEXT");
xsdk_text_draw(24, player_top + 8, 1, 0xFF7F8B96, state->message);
if (guide_open)
xsdk_text_draw(24, 500, 1, 0xFF7F8B96, "GUIDE OPEN - AUDIO CONTINUES IN TITLE");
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
		if (__atomic_load_n(&state->audio.playing, __ATOMIC_ACQUIRE)) {
			audio_stop(&state->audio);
			set_message(state, "Stopped");
		} else if (!go_parent(state)) {
			state->running = false;
		}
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
	if ((pressed & INPUT_GAMEPAD_LEFT_SHOULDER) != 0)
		state->focus = 0;
	if ((pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) != 0)
		state->focus = 1;
	if ((pressed & INPUT_GAMEPAD_START) != 0)
		audio_toggle_pause(&state->audio);
	if ((pressed & INPUT_GAMEPAD_X) != 0)
		move_selection(state, 1);
	if ((pressed & INPUT_GAMEPAD_Y) != 0)
		move_selection(state, -1);
	if ((pressed & INPUT_GAMEPAD_A) != 0)
		(void)enter_selected(state);
}

static void run(struct ui_renderer *ui, uint32_t width, uint32_t height, struct app_state *state)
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
			draw_screen(ui, width, height, state);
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
	struct ui_renderer ui;
	if (!ui_init(&ui))
		xsdk_log_write("xmusic360: continuing with text-only UI");
	struct app_state state = { .running = true };
	find_initial_directory(&state);
	if (!audio_init(&state.audio))
		set_message(&state, "Audio unavailable; browser still ready");
	run(&ui, width, height, &state);
	audio_close(&state.audio);
	xsdk_present_close();
	ui_close(&ui);
	xsdk_text_close();
	status = xsdk_gpu_close();
	xsdk_log_write("xmusic360: stopped with status 0x%08X", (unsigned)status);
	return 0;
}
