/*
Canvas Clone
Copyright (C) 2025 Voidscape Development

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#include <obs-module.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <plugin-support.h>

#include "canvas-clone-source.h"

/* Setting keys */
#define S_TARGET_TYPE "target_type"
#define S_CANVAS "canvas"
#define S_CANVAS_NAME "canvas_name"
#define S_SOURCE "source"
#define S_RENDER_MODE "render_mode"
#define S_AUDIO_MODE "audio_mode"
#define S_AUDIO_SOURCE "audio_source"

/* Setting values */
#define V_TARGET_CANVAS "canvas"
#define V_TARGET_SOURCE "source"
#define V_RENDER_OUTPUT "output"
#define V_RENDER_LIVE "live"
#define V_RENDER_DIRECT "direct"
#define V_AUDIO_OFF "off"
#define V_AUDIO_TARGET "target"
#define V_AUDIO_SOURCE "source"

/* Sentinel used instead of a UUID so the main canvas always resolves */
#define MAIN_CANVAS_ID "main"

enum target_type {
	TARGET_CANVAS,
	TARGET_SOURCE,
};

enum render_mode {
	/* Copy of the canvas output texture, one frame behind */
	RENDER_OUTPUT,
	/* Re-render the canvas program source in place, no added latency */
	RENDER_LIVE,
	/* Draw the canvas output texture itself, falling back to the copy
	 * while the clone sits inside the canvas it clones */
	RENDER_DIRECT,
};

enum audio_mode {
	AUDIO_OFF,
	/* Mirror the audio mix of the cloned canvas/source */
	AUDIO_TARGET,
	/* Mirror the audio mix of a separately picked source */
	AUDIO_SOURCE,
};

struct canvas_clone {
	obs_source_t *self;

	pthread_mutex_t mutex;

	/* Configuration and resolved targets, guarded by mutex */
	enum target_type target_type;
	enum render_mode render_mode;
	enum audio_mode audio_mode;
	char *canvas_id;
	char *canvas_name;
	char *source_id;
	char *audio_id;
	obs_weak_canvas_t *canvas_ref;
	obs_weak_source_t *source_ref;
	obs_weak_source_t *audio_ref;
	uint64_t canvas_retry;
	uint64_t source_retry;
	uint64_t audio_retry;

	/* The source target while it is registered as our active child. Written
	 * on the graphics thread only; child_mutex is a leaf lock so libobs can
	 * enumerate it from any thread, whatever locks that thread holds. */
	pthread_mutex_t child_mutex;
	obs_weak_source_t *child_ref;

	/* Graphics thread only */
	gs_texrender_t *texrender;
	enum gs_color_format texrender_format;
	enum gs_color_space space;
	bool have_frame;
	bool direct;
	bool rendering;

	/* Written on the graphics thread, read from anywhere */
	volatile long cx;
	volatile long cy;
	volatile bool audio_loop;
};

/* ------------------------------------------------------------------------- */
/* Target resolution                                                         */

/* Limits lookups of a target that does not exist (yet) to one per second. */
static inline bool retry_due(uint64_t *next)
{
	const uint64_t now = os_gettime_ns();

	if (now < *next)
		return false;

	*next = now + 1000000000ULL;
	return true;
}

/* Returns a new reference, or NULL. Must be called with the mutex held. */
static obs_canvas_t *acquire_canvas(struct canvas_clone *clone)
{
	obs_canvas_t *canvas = obs_weak_canvas_get_canvas(clone->canvas_ref);

	if (canvas && !obs_canvas_removed(canvas))
		return canvas;

	obs_canvas_release(canvas);
	obs_weak_canvas_release(clone->canvas_ref);
	clone->canvas_ref = NULL;

	if (!clone->canvas_id || !*clone->canvas_id || !retry_due(&clone->canvas_retry))
		return NULL;

	if (strcmp(clone->canvas_id, MAIN_CANVAS_ID) == 0) {
		canvas = obs_get_main_canvas();
	} else {
		canvas = obs_get_canvas_by_uuid(clone->canvas_id);

		/* Canvases owned by other plugins are commonly recreated on
		 * startup with a fresh UUID, so fall back to the name that was
		 * saved alongside it. */
		if (!canvas && clone->canvas_name && *clone->canvas_name)
			canvas = obs_get_canvas_by_name(clone->canvas_name);
	}

	if (canvas && obs_canvas_removed(canvas)) {
		obs_canvas_release(canvas);
		canvas = NULL;
	}

	if (canvas)
		clone->canvas_ref = obs_canvas_get_weak_canvas(canvas);

	return canvas;
}

/* Returns a new reference, or NULL. Must be called with the mutex held. */
static obs_source_t *acquire_source(const char *uuid, obs_weak_source_t **ref, uint64_t *retry)
{
	obs_source_t *source = obs_weak_source_get_source(*ref);

	if (source)
		return source;

	obs_weak_source_release(*ref);
	*ref = NULL;

	if (!uuid || !*uuid || !retry_due(retry))
		return NULL;

	source = obs_get_source_by_uuid(uuid);
	if (source)
		*ref = obs_source_get_weak_source(source);

	return source;
}

/* Returns a new reference to the source whose audio mix is mirrored: the
 * picked source, or channel 0 of the canvas (the program transition, so scene
 * switches and transitions are included). */
static obs_source_t *acquire_audio_target(struct canvas_clone *clone)
{
	obs_canvas_t *canvas = NULL;
	obs_source_t *source = NULL;

	pthread_mutex_lock(&clone->mutex);
	if (clone->audio_mode == AUDIO_SOURCE)
		source = acquire_source(clone->audio_id, &clone->audio_ref, &clone->audio_retry);
	else if (clone->audio_mode == AUDIO_TARGET && clone->target_type == TARGET_SOURCE)
		source = acquire_source(clone->source_id, &clone->source_ref, &clone->source_retry);
	else if (clone->audio_mode == AUDIO_TARGET)
		canvas = acquire_canvas(clone);
	pthread_mutex_unlock(&clone->mutex);

	if (canvas) {
		source = obs_canvas_get_channel(canvas, 0);
		obs_canvas_release(canvas);
	}

	return source;
}

struct find_ctx {
	obs_source_t *self;
	bool found;
};

static void find_self(obs_source_t *parent, obs_source_t *child, void *param)
{
	struct find_ctx *ctx = param;

	UNUSED_PARAMETER(parent);

	if (child == ctx->self)
		ctx->found = true;
}

/* Whether this clone is live somewhere inside root's source tree. */
static bool in_tree(struct canvas_clone *clone, obs_source_t *root)
{
	struct find_ctx ctx = {clone->self, root == clone->self};

	if (root && !ctx.found)
		obs_source_enum_active_tree(root, find_self, &ctx);

	return ctx.found;
}

/* Registers the source target as our active child, which is what makes libobs
 * show, activate and audio-render it for as long as the clone itself is live.
 * libobs refuses a child that already contains this clone, and from then on
 * refuses to add the clone to a scene inside the child, so no loop can form. */
static void set_child(struct canvas_clone *clone, obs_source_t *source)
{
	obs_source_t *old = obs_weak_source_get_source(clone->child_ref);
	obs_weak_source_t *old_ref = clone->child_ref;

	if (source != old || (old_ref && !old)) {
		if (old)
			obs_source_remove_active_child(clone->self, old);
		if (source && !obs_source_add_active_child(clone->self, source))
			source = NULL;

		pthread_mutex_lock(&clone->child_mutex);
		clone->child_ref = source ? obs_source_get_weak_source(source) : NULL;
		pthread_mutex_unlock(&clone->child_mutex);

		obs_weak_source_release(old_ref);
	}

	obs_source_release(old);
}

static void canvas_clone_enum_active_sources(void *data, obs_source_enum_proc_t enum_callback, void *param)
{
	struct canvas_clone *clone = data;

	pthread_mutex_lock(&clone->child_mutex);
	obs_source_t *child = obs_weak_source_get_source(clone->child_ref);
	pthread_mutex_unlock(&clone->child_mutex);

	if (child)
		enum_callback(clone->self, child, param);

	obs_source_release(child);
}

/* ------------------------------------------------------------------------- */
/* Rendering                                                                 */

/* Mirrors how libobs picks the render space of a canvas. */
static inline enum gs_color_space canvas_color_space(obs_canvas_t *canvas, uint32_t *cx, uint32_t *cy)
{
	struct obs_video_info ovi;

	if (!obs_canvas_get_video_info(canvas, &ovi))
		return GS_CS_SRGB;

	*cx = ovi.base_width;
	*cy = ovi.base_height;

	if (ovi.colorspace == VIDEO_CS_2100_PQ || ovi.colorspace == VIDEO_CS_2100_HLG)
		return GS_CS_709_EXTENDED;

	const enum video_format format = ovi.output_format;

	return (format == VIDEO_FORMAT_I010 || format == VIDEO_FORMAT_P010 || format == VIDEO_FORMAT_P216 ||
		format == VIDEO_FORMAT_P416)
		       ? GS_CS_SRGB_16F
		       : GS_CS_SRGB;
}

static inline enum gs_color_space source_color_space(obs_source_t *source)
{
	static const enum gs_color_space preferred[] = {GS_CS_SRGB, GS_CS_SRGB_16F, GS_CS_709_EXTENDED};

	return obs_source_get_color_space(source, OBS_COUNTOF(preferred), preferred);
}

static void free_texrender(struct canvas_clone *clone)
{
	gs_texrender_destroy(clone->texrender);
	clone->texrender = NULL;
	clone->have_frame = false;
}

/* Copies the canvas's finished picture into our own texture. Runs from
 * video_tick, where no canvas texture is bound as a render target, which keeps
 * a clone that sits inside the canvas it is cloning both safe and useful: it
 * shows the previous frame instead of sampling a bound texture. */
static void capture_frame(struct canvas_clone *clone, obs_canvas_t *canvas, uint32_t cx, uint32_t cy)
{
	const enum gs_color_format format = clone->space == GS_CS_SRGB ? GS_RGBA : GS_RGBA16F;

	obs_enter_graphics();

	if (clone->texrender_format != format)
		free_texrender(clone);

	if (!clone->texrender) {
		clone->texrender = gs_texrender_create(format, GS_ZS_NONE);
		clone->texrender_format = format;
	}

	gs_texrender_reset(clone->texrender);

	clone->have_frame = gs_texrender_begin_with_color_space(clone->texrender, cx, cy, clone->space);
	if (clone->have_frame) {
		struct vec4 clear_color;

		vec4_zero(&clear_color);
		gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
		gs_ortho(0.0f, (float)cx, 0.0f, (float)cy, -100.0f, 100.0f);

		obs_render_canvas_texture(canvas);
		gs_texrender_end(clone->texrender);
	}

	obs_leave_graphics();
}

/* The captured frame is premultiplied, which is what scene blending expects,
 * so it is drawn the same way libobs draws a canvas texture. */
static void draw_captured_frame(struct canvas_clone *clone)
{
	gs_texture_t *texture = gs_texrender_get_texture(clone->texrender);
	if (!texture)
		return;

	const char *tech_name = "Draw";
	float multiplier = 1.0f;

	switch (gs_get_color_space()) {
	case GS_CS_SRGB:
	case GS_CS_SRGB_16F:
		if (clone->space == GS_CS_709_EXTENDED)
			tech_name = "DrawTonemap";
		break;
	case GS_CS_709_SCRGB:
		tech_name = "DrawMultiply";
		multiplier = obs_get_video_sdr_white_level() / 80.0f;
		break;
	case GS_CS_709_EXTENDED:
		break;
	}

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *param = gs_effect_get_param_by_name(effect, "image");
	gs_effect_set_texture_srgb(param, texture);
	param = gs_effect_get_param_by_name(effect, "multiplier");
	gs_effect_set_float(param, multiplier);

	const bool previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);

	while (gs_effect_loop(effect, tech_name))
		gs_draw_sprite(texture, 0, 0, 0);

	gs_enable_framebuffer_srgb(previous);
}

static void canvas_clone_video_tick(void *data, float seconds)
{
	struct canvas_clone *clone = data;
	obs_canvas_t *canvas = NULL;
	obs_source_t *source = NULL;
	enum gs_color_space space = GS_CS_SRGB;
	uint32_t cx = 0;
	uint32_t cy = 0;

	UNUSED_PARAMETER(seconds);

	pthread_mutex_lock(&clone->mutex);
	const enum render_mode mode = clone->render_mode;
	if (clone->target_type == TARGET_CANVAS)
		canvas = acquire_canvas(clone);
	else
		source = acquire_source(clone->source_id, &clone->source_ref, &clone->source_retry);
	pthread_mutex_unlock(&clone->mutex);

	if (source && (source == clone->self || obs_source_removed(source))) {
		obs_source_release(source);
		source = NULL;
	}

	set_child(clone, source);

	if (canvas) {
		space = canvas_color_space(canvas, &cx, &cy);
	} else if (source && clone->child_ref) {
		cx = obs_source_get_width(source);
		cy = obs_source_get_height(source);
		space = source_color_space(source);
	}

	obs_source_release(source);

	clone->space = space;
	os_atomic_set_long(&clone->cx, (long)cx);
	os_atomic_set_long(&clone->cy, (long)cy);

	/* Mirroring a mix this clone is itself part of would feed back. */
	source = acquire_audio_target(clone);
	os_atomic_set_bool(&clone->audio_loop, in_tree(clone, source));
	obs_source_release(source);

	/* Everything below only matters while the clone is on screen, so a
	 * hidden clone costs no GPU work and holds no texture. */
	const bool showing = canvas && cx && cy && obs_source_showing(clone->self);

	/* Sampling the canvas texture directly is only possible while it is not
	 * the render target, i.e. while this clone is not inside that canvas. */
	clone->direct = false;
	if (showing && mode == RENDER_DIRECT) {
		source = obs_canvas_get_channel(canvas, 0);
		clone->direct = !in_tree(clone, source);
		obs_source_release(source);
	}

	if (showing && mode != RENDER_LIVE && !clone->direct) {
		capture_frame(clone, canvas, cx, cy);
	} else if (clone->texrender) {
		obs_enter_graphics();
		free_texrender(clone);
		obs_leave_graphics();
	}

	obs_canvas_release(canvas);
}

static void canvas_clone_video_render(void *data, gs_effect_t *effect)
{
	struct canvas_clone *clone = data;
	obs_canvas_t *canvas = NULL;
	obs_source_t *source = NULL;

	UNUSED_PARAMETER(effect);

	pthread_mutex_lock(&clone->mutex);
	const bool live = clone->target_type == TARGET_SOURCE || clone->render_mode == RENDER_LIVE;
	if (clone->target_type == TARGET_CANVAS && (live || clone->direct))
		canvas = acquire_canvas(clone);
	pthread_mutex_unlock(&clone->mutex);

	if (!live) {
		if (canvas)
			obs_render_canvas_texture(canvas);
		else if (clone->have_frame)
			draw_captured_frame(clone);
		obs_canvas_release(canvas);
		return;
	}

	/* A source target is only drawn once it is registered as our child */
	source = canvas ? obs_canvas_get_channel(canvas, 0) : obs_weak_source_get_source(clone->child_ref);
	obs_canvas_release(canvas);

	/* Nothing is buffered here, so a clone placed inside the canvas it
	 * clones has to stop rather than recurse. */
	if (source && source != clone->self && !clone->rendering) {
		clone->rendering = true;
		obs_source_video_render(source);
		clone->rendering = false;
	}

	obs_source_release(source);
}

static uint32_t canvas_clone_get_width(void *data)
{
	struct canvas_clone *clone = data;

	return (uint32_t)os_atomic_load_long(&clone->cx);
}

static uint32_t canvas_clone_get_height(void *data)
{
	struct canvas_clone *clone = data;

	return (uint32_t)os_atomic_load_long(&clone->cy);
}

static enum gs_color_space canvas_clone_get_color_space(void *data, size_t count,
							const enum gs_color_space *preferred_spaces)
{
	struct canvas_clone *clone = data;

	/* Refreshed every tick, so nothing has to be resolved or locked here */
	for (size_t i = 0; i < count; i++) {
		if (preferred_spaces[i] == clone->space)
			return clone->space;
	}

	return count ? preferred_spaces[0] : clone->space;
}

/* ------------------------------------------------------------------------- */
/* Audio                                                                     */

static bool canvas_clone_audio_render(void *data, uint64_t *ts_out, struct obs_source_audio_mix *audio_output,
				      uint32_t mixers, size_t channels, size_t sample_rate)
{
	struct canvas_clone *clone = data;

	UNUSED_PARAMETER(sample_rate);

	obs_source_t *target = os_atomic_load_bool(&clone->audio_loop) ? NULL : acquire_audio_target(clone);

	/* The target composites its own mix once per audio tick; this reads the
	 * result of that, which keeps transition fades and per-source volumes
	 * intact. A canvas or separately picked source has to be live somewhere
	 * else in OBS for that mix to exist. */
	uint64_t timestamp = 0;
	if (target && !obs_source_audio_pending(target))
		timestamp = obs_source_get_audio_timestamp(target);

	if (timestamp) {
		struct obs_source_audio_mix target_audio;
		obs_source_get_audio_mix(target, &target_audio);

		for (size_t mix = 0; mix < MAX_AUDIO_MIXES; mix++) {
			if ((mixers & (1 << mix)) == 0)
				continue;

			for (size_t ch = 0; ch < channels; ch++)
				memcpy(audio_output->output[mix].data[ch], target_audio.output[mix].data[ch],
				       AUDIO_OUTPUT_FRAMES * sizeof(float));
		}
	}

	obs_source_release(target);

	*ts_out = timestamp;
	return timestamp != 0;
}

/* ------------------------------------------------------------------------- */
/* Properties                                                                */

static bool add_canvas_to_list(void *param, obs_canvas_t *canvas)
{
	obs_property_t *list = param;

	if (!obs_canvas_has_video(canvas) || obs_canvas_removed(canvas))
		return true;

	const uint32_t flags = obs_canvas_get_flags(canvas);

	if (flags & MAIN) {
		obs_property_list_add_string(list, obs_module_text("Canvas.Main"), MAIN_CANVAS_ID);
		return true;
	}

	const char *name = obs_canvas_get_name(canvas);
	obs_property_list_add_string(list, name && *name ? name : obs_module_text("Canvas.Unnamed"),
				     obs_canvas_get_uuid(canvas));

	return true;
}

struct scene_enum_ctx {
	obs_property_t *list;
	const char *prefix;
	bool audio;
};

static void add_source_to_list(struct scene_enum_ctx *ctx, obs_source_t *source)
{
	const uint32_t flags = obs_source_get_output_flags(source);
	const uint32_t wanted = ctx->audio ? (OBS_SOURCE_AUDIO | OBS_SOURCE_COMPOSITE) : OBS_SOURCE_VIDEO;

	if ((flags & wanted) == 0)
		return;

	const char *name = obs_source_get_name(source);
	if (!name)
		return;

	if (ctx->prefix) {
		struct dstr label = {0};

		dstr_printf(&label, "%s: %s", ctx->prefix, name);
		obs_property_list_add_string(ctx->list, label.array, obs_source_get_uuid(source));
		dstr_free(&label);
	} else {
		obs_property_list_add_string(ctx->list, name, obs_source_get_uuid(source));
	}
}

static bool add_scene_to_list(void *param, obs_source_t *source)
{
	add_source_to_list(param, source);
	return true;
}

static bool add_input_to_list(void *param, obs_source_t *source)
{
	add_source_to_list(param, source);
	return true;
}

static bool add_canvas_scenes_to_list(void *param, obs_canvas_t *canvas)
{
	struct scene_enum_ctx *ctx = param;
	const uint32_t flags = obs_canvas_get_flags(canvas);
	const char *name = obs_canvas_get_name(canvas);

	if (obs_canvas_removed(canvas))
		return true;

	/* Scenes of the main canvas are listed unprefixed; scenes belonging to
	 * another canvas are prefixed with the canvas they live on. */
	ctx->prefix = (flags & MAIN) ? NULL : name;
	obs_canvas_enum_scenes(canvas, add_scene_to_list, ctx);
	ctx->prefix = NULL;

	return true;
}

static void fill_source_list(obs_property_t *list, bool audio)
{
	struct scene_enum_ctx ctx = {
		.list = list,
		.prefix = NULL,
		.audio = audio,
	};

	obs_enum_canvases(add_canvas_scenes_to_list, &ctx);
	obs_enum_sources(add_input_to_list, &ctx);
}

/* Keeps the human readable canvas name in settings so a canvas that another
 * plugin recreates with a new UUID can still be found by name. */
static void store_canvas_name(obs_data_t *settings)
{
	const char *id = obs_data_get_string(settings, S_CANVAS);

	if (!id || !*id || strcmp(id, MAIN_CANVAS_ID) == 0)
		return;

	obs_canvas_t *canvas = obs_get_canvas_by_uuid(id);
	if (!canvas)
		return;

	const char *name = obs_canvas_get_name(canvas);
	if (name && *name)
		obs_data_set_string(settings, S_CANVAS_NAME, name);

	obs_canvas_release(canvas);
}

static bool target_type_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	const bool is_canvas = strcmp(obs_data_get_string(settings, S_TARGET_TYPE), V_TARGET_SOURCE) != 0;

	UNUSED_PARAMETER(property);

	obs_property_set_visible(obs_properties_get(props, S_CANVAS), is_canvas);
	obs_property_set_visible(obs_properties_get(props, S_SOURCE), !is_canvas);
	obs_property_set_visible(obs_properties_get(props, S_RENDER_MODE), is_canvas);

	store_canvas_name(settings);

	return true;
}

static bool audio_mode_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	const bool pick_source = strcmp(obs_data_get_string(settings, S_AUDIO_MODE), V_AUDIO_SOURCE) == 0;

	UNUSED_PARAMETER(property);

	obs_property_set_visible(obs_properties_get(props, S_AUDIO_SOURCE), pick_source);

	return true;
}

/* A canvas owned by another plugin may not exist yet (or at all); keep the
 * saved selection visible in the list instead of silently resetting it. */
static void keep_missing_canvas_in_list(obs_property_t *list, struct canvas_clone *clone)
{
	pthread_mutex_lock(&clone->mutex);

	const char *id = clone->canvas_id;
	if (!id || !*id)
		goto unlock;

	const size_t count = obs_property_list_item_count(list);
	for (size_t i = 0; i < count; i++) {
		if (strcmp(obs_property_list_item_string(list, i), id) == 0)
			goto unlock;
	}

	struct dstr label = {0};

	dstr_printf(&label, "%s %s", clone->canvas_name && *clone->canvas_name ? clone->canvas_name : id,
		    obs_module_text("Canvas.Missing"));
	obs_property_list_add_string(list, label.array, id);
	dstr_free(&label);

unlock:
	pthread_mutex_unlock(&clone->mutex);
}

static obs_properties_t *canvas_clone_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_property_t *prop;

	prop = obs_properties_add_list(props, S_TARGET_TYPE, obs_module_text("TargetType"), OBS_COMBO_TYPE_LIST,
				       OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(prop, obs_module_text("TargetType.Canvas"), V_TARGET_CANVAS);
	obs_property_list_add_string(prop, obs_module_text("TargetType.Source"), V_TARGET_SOURCE);
	obs_property_set_modified_callback(prop, target_type_modified);

	prop = obs_properties_add_list(props, S_CANVAS, obs_module_text("Canvas"), OBS_COMBO_TYPE_LIST,
				       OBS_COMBO_FORMAT_STRING);
	obs_enum_canvases(add_canvas_to_list, prop);
	if (data)
		keep_missing_canvas_in_list(prop, data);

	prop = obs_properties_add_list(props, S_SOURCE, obs_module_text("Source"), OBS_COMBO_TYPE_LIST,
				       OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(prop, obs_module_text("Source.None"), "");
	fill_source_list(prop, false);

	prop = obs_properties_add_list(props, S_RENDER_MODE, obs_module_text("RenderMode"), OBS_COMBO_TYPE_LIST,
				       OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(prop, obs_module_text("RenderMode.Output"), V_RENDER_OUTPUT);
	obs_property_list_add_string(prop, obs_module_text("RenderMode.Direct"), V_RENDER_DIRECT);
	obs_property_list_add_string(prop, obs_module_text("RenderMode.Live"), V_RENDER_LIVE);
	obs_property_set_long_description(prop, obs_module_text("RenderMode.Description"));

	prop = obs_properties_add_list(props, S_AUDIO_MODE, obs_module_text("AudioMode"), OBS_COMBO_TYPE_LIST,
				       OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(prop, obs_module_text("AudioMode.Off"), V_AUDIO_OFF);
	obs_property_list_add_string(prop, obs_module_text("AudioMode.Target"), V_AUDIO_TARGET);
	obs_property_list_add_string(prop, obs_module_text("AudioMode.Source"), V_AUDIO_SOURCE);
	obs_property_set_long_description(prop, obs_module_text("AudioMode.Description"));
	obs_property_set_modified_callback(prop, audio_mode_modified);

	prop = obs_properties_add_list(props, S_AUDIO_SOURCE, obs_module_text("AudioSource"), OBS_COMBO_TYPE_LIST,
				       OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(prop, obs_module_text("Source.None"), "");
	fill_source_list(prop, true);

	return props;
}

static void canvas_clone_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, S_TARGET_TYPE, V_TARGET_CANVAS);
	obs_data_set_default_string(settings, S_CANVAS, MAIN_CANVAS_ID);
	obs_data_set_default_string(settings, S_RENDER_MODE, V_RENDER_OUTPUT);
	obs_data_set_default_string(settings, S_AUDIO_MODE, V_AUDIO_OFF);
}

/* ------------------------------------------------------------------------- */
/* Source callbacks                                                          */

static const char *canvas_clone_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);

	return obs_module_text("CanvasClone");
}

static inline void replace_string(char **dst, const char *value)
{
	bfree(*dst);
	*dst = bstrdup(value ? value : "");
}

static void canvas_clone_update(void *data, obs_data_t *settings)
{
	struct canvas_clone *clone = data;

	const char *target_type = obs_data_get_string(settings, S_TARGET_TYPE);
	const char *canvas_id = obs_data_get_string(settings, S_CANVAS);
	const char *canvas_name = obs_data_get_string(settings, S_CANVAS_NAME);
	const char *source_id = obs_data_get_string(settings, S_SOURCE);
	const char *render_mode = obs_data_get_string(settings, S_RENDER_MODE);
	const char *audio_mode = obs_data_get_string(settings, S_AUDIO_MODE);
	const char *audio_id = obs_data_get_string(settings, S_AUDIO_SOURCE);

	pthread_mutex_lock(&clone->mutex);

	clone->target_type = strcmp(target_type, V_TARGET_SOURCE) == 0 ? TARGET_SOURCE : TARGET_CANVAS;

	if (strcmp(render_mode, V_RENDER_LIVE) == 0)
		clone->render_mode = RENDER_LIVE;
	else if (strcmp(render_mode, V_RENDER_DIRECT) == 0)
		clone->render_mode = RENDER_DIRECT;
	else
		clone->render_mode = RENDER_OUTPUT;

	if (strcmp(audio_mode, V_AUDIO_TARGET) == 0)
		clone->audio_mode = AUDIO_TARGET;
	else if (strcmp(audio_mode, V_AUDIO_SOURCE) == 0)
		clone->audio_mode = AUDIO_SOURCE;
	else
		clone->audio_mode = AUDIO_OFF;

	if (!clone->canvas_id || strcmp(clone->canvas_id, canvas_id) != 0) {
		replace_string(&clone->canvas_id, canvas_id);
		obs_weak_canvas_release(clone->canvas_ref);
		clone->canvas_ref = NULL;
		clone->canvas_retry = 0;
	}

	replace_string(&clone->canvas_name, canvas_name);

	if (!clone->source_id || strcmp(clone->source_id, source_id) != 0) {
		replace_string(&clone->source_id, source_id);
		obs_weak_source_release(clone->source_ref);
		clone->source_ref = NULL;
		clone->source_retry = 0;
	}

	if (!clone->audio_id || strcmp(clone->audio_id, audio_id) != 0) {
		replace_string(&clone->audio_id, audio_id);
		obs_weak_source_release(clone->audio_ref);
		clone->audio_ref = NULL;
		clone->audio_retry = 0;
	}

	const bool audio_active = clone->audio_mode != AUDIO_OFF;

	pthread_mutex_unlock(&clone->mutex);

	/* Stays silent until the next tick has ruled out a feedback loop */
	os_atomic_set_bool(&clone->audio_loop, true);

	/* Only put an entry in the audio mixer when audio is actually cloned. */
	obs_source_set_audio_active(clone->self, audio_active);

	store_canvas_name(settings);
}

static void *canvas_clone_create(obs_data_t *settings, obs_source_t *source)
{
	struct canvas_clone *clone = bzalloc(sizeof(struct canvas_clone));

	clone->self = source;
	clone->texrender_format = GS_RGBA;
	pthread_mutex_init(&clone->mutex, NULL);
	pthread_mutex_init(&clone->child_mutex, NULL);

	canvas_clone_update(clone, settings);

	return clone;
}

static void canvas_clone_destroy(void *data)
{
	struct canvas_clone *clone = data;

	obs_enter_graphics();
	free_texrender(clone);
	obs_leave_graphics();

	obs_weak_source_release(clone->child_ref);
	obs_weak_canvas_release(clone->canvas_ref);
	obs_weak_source_release(clone->source_ref);
	obs_weak_source_release(clone->audio_ref);

	bfree(clone->canvas_id);
	bfree(clone->canvas_name);
	bfree(clone->source_id);
	bfree(clone->audio_id);

	pthread_mutex_destroy(&clone->child_mutex);
	pthread_mutex_destroy(&clone->mutex);
	bfree(clone);
}

/* OBS_SOURCE_COMPOSITE must not be set here: libobs rejects a source that
 * declares both OBS_SOURCE_COMPOSITE and OBS_SOURCE_AUDIO ("Composite sources
 * cannot be audio sources") and the whole source then never registers, so it
 * never shows up in the Add Source menu. OBS_SOURCE_AUDIO alone allocates the
 * mix buffers the audio_render callback writes into and is what puts the source
 * in the audio mixer once obs_source_set_audio_active() turns it on. */
struct obs_source_info canvas_clone_source_info = {
	.id = "canvas_clone",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB,
	.icon_type = OBS_ICON_TYPE_CUSTOM,
	.get_name = canvas_clone_get_name,
	.create = canvas_clone_create,
	.destroy = canvas_clone_destroy,
	.update = canvas_clone_update,
	.get_defaults = canvas_clone_defaults,
	.get_properties = canvas_clone_properties,
	.get_width = canvas_clone_get_width,
	.get_height = canvas_clone_get_height,
	.video_tick = canvas_clone_video_tick,
	.video_render = canvas_clone_video_render,
	.video_get_color_space = canvas_clone_get_color_space,
	.enum_active_sources = canvas_clone_enum_active_sources,
	.audio_render = canvas_clone_audio_render,
};
