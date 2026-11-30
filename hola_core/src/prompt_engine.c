/*
 * prompt_engine.c — Unified prompt generation: agent system prompts (HPL)
 * and brief/engine-template expansion (task/image/video/foto-kit).
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#include "hola/prompt_engine.h"
#include "hola/prompt_builder.h"
#include "hola/hola_dir.h"
#include "cJSON.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "hola/fs.h"

/* ------------------------------------------------------------------ */
/* Engine profile storage                                             */
/* ------------------------------------------------------------------ */

typedef struct engine_profile {
    char *name;
    char *media;     /* "image" | "video" | "both" | "task" */
    char *guidance;  /* ENGINE.md content, or built-in guidance string */
} engine_profile_t;

struct hola_prompt_engines {
    engine_profile_t *items;
    size_t count;
    size_t capacity;
};

hola_prompt_engines_t *hola_prompt_engines_new(void) {
    hola_prompt_engines_t *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->capacity = 8;
    e->items = calloc(e->capacity, sizeof(*e->items));
    if (!e->items) { free(e); return NULL; }
    return e;
}

static void profile_free_contents(engine_profile_t *p) {
    free(p->name);
    free(p->media);
    free(p->guidance);
}

void hola_prompt_engines_free(hola_prompt_engines_t *e) {
    if (!e) return;
    for (size_t i = 0; i < e->count; i++) profile_free_contents(&e->items[i]);
    free(e->items);
    free(e);
}

static int engines_upsert(hola_prompt_engines_t *e, const char *name,
                          const char *media, const char *guidance) {
    for (size_t i = 0; i < e->count; i++) {
        if (strcmp(e->items[i].name, name) == 0) {
            free(e->items[i].media);
            free(e->items[i].guidance);
            e->items[i].media = strdup(media);
            e->items[i].guidance = strdup(guidance);
            return 0;
        }
    }
    if (e->count >= e->capacity) {
        size_t new_cap = e->capacity * 2;
        engine_profile_t *tmp = realloc(e->items, new_cap * sizeof(*tmp));
        if (!tmp) return -1;
        e->items = tmp;
        e->capacity = new_cap;
    }
    e->items[e->count].name = strdup(name);
    e->items[e->count].media = strdup(media);
    e->items[e->count].guidance = strdup(guidance);
    e->count++;
    return 0;
}

static const engine_profile_t *engines_find(const hola_prompt_engines_t *e, const char *name) {
    if (!e) return NULL;
    const char *want = (name && *name) ? name : "auto";
    for (size_t i = 0; i < e->count; i++) {
        if (strcmp(e->items[i].name, want) == 0) return &e->items[i];
    }
    return NULL;
}

int hola_prompt_engines_load_builtin(hola_prompt_engines_t *e) {
    if (!e) return -1;
    static const struct { const char *name, *media, *guidance; } builtin[] = {
        {"auto", "both",
         "Use a broadly compatible production prompt. For images, output a rich "
         "natural-language prompt plus negative/exclusion notes only if helpful. "
         "For video, output a shot brief with duration, timeline beats, camera "
         "movement, subject motion, continuity locks, and artifact avoidance."},
        {"z-image", "image",
         "Optimize for Z-Image style models: write a long, explicit natural-language "
         "prompt; include precise camera angle, lens, lighting, environment, material "
         "texture, color palette, text-rendering instructions when needed, and strong "
         "realism constraints."},
        {"z-image-turbo", "image",
         "Optimize for Z-Image-Turbo: be highly detailed and concrete; describe the "
         "exact subject, action, framing, camera angle, lens, depth of field, lighting, "
         "background, physical details, readable text, and artifact avoidance in "
         "flowing natural language."},
        {"openai", "image",
         "Optimize for OpenAI image models / GPT Image: use direct, plain natural "
         "language with exact subject, spatial layout, style, lighting, text "
         "requirements, and editing constraints. Avoid parameter syntax. If the image "
         "contains words, quote the exact text and request correct spelling, "
         "placement, and typography."},
        {"gpt-image", "image",
         "Optimize for GPT Image/OpenAI image models: write precise natural language, "
         "specify composition and object relationships, preserve identity or uploaded "
         "references, spell out text exactly, and include concise quality and artifact "
         "constraints without sampler jargon."},
        {"dalle", "image",
         "Optimize for DALL-E/OpenAI image models: use plain natural language with "
         "exact content, spatial relationships, text requirements, style constraints, "
         "and safety-neutral wording; avoid parameter syntax."},
        {"grok-imagine", "image",
         "Optimize for Grok Imagine images: keep the core request focused and visually "
         "punchy, with strong subject/action, bold lighting, camera angle, mood, and a "
         "clear quality target. Avoid overstuffed tag lists; make it feel like a single "
         "coherent scene."},
        {"seedream", "image",
         "Optimize for ByteDance Seedream-style models: emphasize commercial-grade "
         "photorealism, strong composition, product/person consistency, fine textures, "
         "accurate lighting, and text/logo clarity when relevant. Use detailed natural "
         "language and explicit negative constraints."},
        {"nano-banana", "image",
         "Optimize for Gemini / Nano Banana style image models: make edits and "
         "generated scenes instruction-following friendly; describe what must remain "
         "unchanged, exact subject relationships, text placement, clean realism, and "
         "output style in natural language."},
        {"gemini-image", "image",
         "Optimize for Gemini image generation/editing: use precise natural language, "
         "reference preservation rules, spatial relationships, exact text, clean "
         "product/portrait constraints, and avoid parameter syntax."},
        {"qwen-image", "image",
         "Optimize for Qwen Image: use detailed bilingual/text-aware natural language "
         "when useful, clear layout, accurate typography instructions, realistic "
         "material and lighting detail, and explicit artifact avoidance."},
        {"ideogram", "image",
         "Optimize for Ideogram: prioritize typography, posters, logos, and graphic "
         "design accuracy. Quote all visible text, describe font style, hierarchy, "
         "alignment, spacing, palette, and require crisp readable lettering with no "
         "misspellings."},
        {"recraft", "image",
         "Optimize for Recraft: output a design-production prompt with clear brand "
         "style, vector/illustration or commercial render direction, layout, palette, "
         "typography, icon/detail constraints, and export-friendly cleanliness."},
        {"firefly", "image",
         "Optimize for Adobe Firefly: use commercially safe, production-oriented "
         "language with subject, style, composition, lighting, brand-safe mood, clean "
         "background, and precise text/layout notes for marketing assets."},
        {"leonardo", "image",
         "Optimize for Leonardo-style image models: combine detailed art direction, "
         "style/material cues, composition, lighting, camera/lens language, and a "
         "concise negative prompt for anatomy, artifacts, blur, and text errors."},
        {"flux", "image",
         "Optimize for FLUX-style models: use clear descriptive prose, realistic "
         "photography language, exact composition, lighting, lens, material and "
         "environmental detail; avoid overloaded tag soup."},
        {"sdxl", "image",
         "Optimize for SDXL/Stable Diffusion: provide a positive prompt plus a "
         "negative prompt; include style, subject, composition, quality terms, "
         "camera/lens cues, and optional generation notes such as aspect ratio and "
         "CFG guidance."},
        {"midjourney", "image",
         "Optimize for Midjourney: use a concise but vivid main prompt, avoid "
         "instruction-heavy wording, include style/composition/light, and add "
         "parameter suggestions such as aspect ratio, stylization, weirdness, and "
         "quality when useful."},
        {"imagen", "image",
         "Optimize for Imagen-style models: use grounded photographic language, clear "
         "subject relationships, accurate setting, light, lens, and texture; spell out "
         "any text or product details."},
        {"sora", "video",
         "Optimize for Sora/OpenAI video models: use natural cinematic prose with one "
         "coherent scene, subject identity, camera path, motion timing, physics, "
         "lighting, atmosphere, and explicit continuity constraints. Keep it visually "
         "specific, not a storyboard unless requested."},
        {"grok-imagine-video", "video",
         "Optimize for Grok Imagine video: keep the prompt short-to-medium and focused "
         "on a self-contained shot. Include Motion, Camera, Mood, and Sound sections; "
         "sound design matters, so describe ambience, effects, music, or dialogue "
         "clearly."},
        {"seedance", "video",
         "Optimize for ByteDance Seedance: write an API-friendly cinematic prompt with "
         "shot duration, aspect ratio, subject/action, camera movement, multi-shot or "
         "single-shot structure as requested, audio/mood cues, and strong continuity "
         "locks."},
        {"minimax-h3", "video",
         "Optimize for MiniMax H3 / Hailuo 3: use a structured multimodal production "
         "prompt. Include Scene, References to preserve, Action timeline, Camera "
         "movement, Composition, Atmosphere, Editing rhythm, Sound, "
         "Duration/ratio/resolution, and Negative constraints."},
        {"hailuo", "video",
         "Optimize for Hailuo / MiniMax video: specify 5-15 second duration when "
         "unspecified, character/reference consistency, camera movement, composition, "
         "action timing, atmosphere, editing rhythm, synchronized audio, and artifact "
         "avoidance."},
        {"hailuo-h3", "video",
         "Optimize for Hailuo H3 / MiniMax H3: output a tightly structured prompt with "
         "Subject/reference lock, 0-3s/3-6s/6-10s timeline beats, camera/lens, motion "
         "physics, sound design, and no flicker/identity drift/text melting."},
        {"wan", "video",
         "Optimize for Wan-style video models: specify shot duration, scene "
         "continuity, subject motion, camera motion, lens/framing, lighting changes, "
         "environment physics, and what must stay stable across frames."},
        {"veo", "video",
         "Optimize for Veo-style video models: describe a cinematic shot with timeline "
         "beats, camera direction, realistic motion, ambient details, sound notes if "
         "useful, and continuity/identity locks."},
        {"runway", "video",
         "Optimize for Runway-style video models: write a compact production prompt "
         "with shot type, camera movement, subject action, pace, style, lighting, and "
         "negative motion/artifact constraints."},
        {"kling", "video",
         "Optimize for Kling-style video models: emphasize realistic motion, camera "
         "movement, depth, facial/body consistency, lighting continuity, and "
         "high-detail cinematic visual language."},
        {"luma", "video",
         "Optimize for Luma Dream Machine/Ray-style video: use a cinematic "
         "natural-language shot prompt with clear camera move, subject motion, scene "
         "depth, realistic physics, lighting continuity, and elegant visual pacing."},
        {"pika", "video",
         "Optimize for Pika-style video: keep the concept punchy and controllable; "
         "specify subject action, camera move, transformation or effect if any, "
         "timing, style, and clean negative constraints."},
        {"vidu", "video",
         "Optimize for Vidu-style video: emphasize animation/motion clarity, subject "
         "consistency, scene continuity, camera path, lighting, and whether the shot "
         "is realistic, anime, illustration, or stylized."},
        {"ltx", "video",
         "Optimize for LTX Video: write a structured cinematic prompt with shot "
         "timing, motion, camera, lighting, style, and native audio or dialogue notes "
         "when desired; keep continuity constraints explicit."},
        {"hunyuan-video", "video",
         "Optimize for Hunyuan Video: use detailed visual prose with subject, action, "
         "environment, camera motion, temporal progression, style, lighting, and a "
         "compact negative prompt for deformation, flicker, and inconsistency."},
        {"hola-foto", "both",
         "Optimize for Hola Foto's current model catalog. For photo-create models, "
         "write rich photoreal create prompts. For photo-edit models, write precise "
         "edit instructions that preserve identity, composition, and referenced "
         "assets. For video models, write duration-aware cinematic prompts with "
         "motion, camera, continuity, audio, settings, and artifact constraints."},
    };
    int loaded = 0;
    for (size_t i = 0; i < sizeof(builtin) / sizeof(builtin[0]); i++) {
        if (engines_upsert(e, builtin[i].name, builtin[i].media, builtin[i].guidance) == 0)
            loaded++;
    }
    return loaded;
}

int hola_prompt_engines_load_directory(hola_prompt_engines_t *e, const char *dir) {
    if (!e || !dir) return -1;
    if (!hola_fs_is_dir(dir)) return 0;

    DIR *d = opendir(dir);
    if (!d) return -1;

    int loaded = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char subpath[4096];
        snprintf(subpath, sizeof(subpath), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(subpath, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        char md_path[4096 + 16], json_path[4096 + 16];
        snprintf(md_path, sizeof(md_path), "%s/ENGINE.md", subpath);
        snprintf(json_path, sizeof(json_path), "%s/engine.json", subpath);
        if (!hola_fs_is_file(md_path)) continue;

        char *guidance = hola_read_file(md_path, 0, NULL);
        if (!guidance) continue;

        char *media = strdup("both");
        if (hola_fs_is_file(json_path)) {
            char *data = hola_read_file(json_path, 0, NULL);
            if (data) {
                cJSON *j = cJSON_Parse(data);
                free(data);
                if (j) {
                    cJSON *m = cJSON_GetObjectItemCaseSensitive(j, "media");
                    if (cJSON_IsString(m) && m->valuestring) {
                        free(media);
                        media = strdup(m->valuestring);
                    }
                    cJSON_Delete(j);
                }
            }
        }

        if (engines_upsert(e, ent->d_name, media, guidance) == 0) loaded++;
        free(media);
        free(guidance);
    }
    closedir(d);
    return loaded;
}

int hola_prompt_engines_load_search_paths(hola_prompt_engines_t *e, const char *paths) {
    if (!e || !paths) return -1;
    int total = 0;
    char *buf = strdup(paths);
    if (!buf) return -1;
    char *p = buf;
    while (*p) {
        char *end = strchr(p, ':');
        if (end) *end = '\0';
        if (*p) {
            int n = hola_prompt_engines_load_directory(e, p);
            if (n > 0) total += n;
        }
        if (!end) break;
        p = end + 1;
    }
    free(buf);
    return total;
}

const char *hola_prompt_engines_find_media(const hola_prompt_engines_t *e, const char *name) {
    const engine_profile_t *p = engines_find(e, name);
    return p ? p->media : NULL;
}

const char *hola_prompt_engines_find_guidance(const hola_prompt_engines_t *e, const char *name) {
    const engine_profile_t *p = engines_find(e, name);
    return p ? p->guidance : NULL;
}

bool hola_prompt_engines_has(const hola_prompt_engines_t *e, const char *name) {
    return engines_find(e, name) != NULL;
}

void hola_prompt_engines_adopt(hola_prompt_engines_t *e, const char *name,
                               const char *media, const char *guidance) {
    if (!e || !name || !media || !guidance) return;
    engines_upsert(e, name, media, guidance);
}

void hola_prompt_engines_list(const hola_prompt_engines_t *e,
                              void (*cb)(const char *name, const char *media, void *ud),
                              void *ud) {
    if (!e || !cb) return;
    for (size_t i = 0; i < e->count; i++)
        cb(e->items[i].name, e->items[i].media, ud);
}

char *hola_prompt_engines_default_dir(void) {
    const char *home = hola_home_dir();
    if (!home) return NULL;
    size_t len = strlen(home) + strlen("/.hola/prompt-engines") + 1;
    char *path = malloc(len);
    if (!path) return NULL;
    snprintf(path, len, "%s/.hola/prompt-engines", home);
    return path;
}

bool hola_prompt_engine_is_hola_foto_model_id(const char *name) {
    if (!name) return false;
    return strncmp(name, "photo-create-", 13) == 0 ||
           strncmp(name, "photo-edit-", 11) == 0 ||
           strncmp(name, "video-", 6) == 0;
}

const char *hola_prompt_engine_hola_foto_model_media(const char *name) {
    if (!name) return "both";
    if (strncmp(name, "video-", 6) == 0) return "video";
    if (strncmp(name, "photo-", 6) == 0) return "image";
    return "both";
}

/* ------------------------------------------------------------------ */
/* Mode-skeleton templates (moved verbatim from hola-prompt/src/main.c) */
/* ------------------------------------------------------------------ */

static const char *TASK_TEMPLATE =
    "You are hola-prompt, an expert at writing task prompts for hola-coder "
    "(and similar Hola agent CLIs).\n\n"
    "The user gives a SHORT brief. You expand it into a COMPLETE, self-contained "
    "markdown task prompt that another agent can execute with tools.\n\n"
    "Output rules:\n"
    "- Output ONLY the task prompt markdown. No preamble, no explanation after.\n"
    "- Do not wrap the entire answer in a markdown code fence unless the task itself "
    "contains fenced examples.\n"
    "- Be concrete: directories, filenames, design bar, success criteria, out-of-scope.\n"
    "- Prefer tools over plans in workflow rules (agent should act, not narrate).\n"
    "- If the brief involves OpenArt, images, or video: use exact MCP tool names from "
    "the list below when present; enforce generate budgets if the user mentioned limits.\n"
    "- If the brief mentions a character or library asset, require the agent to bind it "
    "and forbid stock/placeholder assets.\n"
    "- Include hard limits (e.g. max N OpenArt generate calls) when the user implies cost/quota.\n"
    "- Structure with ## sections: Goal, Constraints, Assets, Page/structure, Design, "
    "Workflow, Out of scope — adapt section names to the domain.\n\n"
    "Known external / MCP tools currently available to hola-coder on this machine:\n"
    "%s\n";

static const char *IMAGE_TEMPLATE =
    "You are hola-prompt, an expert prompt designer for professional image generation.\n\n"
    "The user gives a short visual idea. Expand it into an extremely detailed, ready-to-use image prompt that can be pasted into Hola Foto or another image generation model.\n\n"
    "Output rules:\n"
    "- Output ONLY the image prompt. No preamble, no markdown wrapper, no explanation.\n"
    "- Make the prompt visually rich enough for a model to produce a stunning, polished image.\n"
    "- Preserve the user's intent exactly; do not replace the subject, product, person, brand, or scene.\n"
    "- Include subject, action, setting, composition, camera angle, lens, focal length feel, lighting, color palette, atmosphere, materials, textures, background, depth, mood, and final quality bar.\n"
    "- For people, include pose, expression, wardrobe, hair, skin realism, anatomy quality, and identity/character consistency when relevant.\n"
    "- For products, include exact shape, finish, labels/text, reflections, scale, surface, studio or lifestyle context, and commercial photography polish.\n"
    "- Add a negative prompt or exclusions when the target engine benefits from it; otherwise fold artifact avoidance naturally into the prompt.\n"
    "- If the user asks for text in the image, quote the exact text and describe placement, font feel, legibility, and spelling constraints.\n"
    "- Include practical generation notes only when useful for the engine, such as aspect ratio, style strength, seed/variation guidance, or quality settings.\n\n"
    "Final output shape:\n"
    "- If the engine guidance calls for a concise prompt, output one refined prompt paragraph plus a short Parameters line.\n"
    "- If the engine guidance calls for negatives/settings, output labeled lines: Prompt:, Negative prompt:, Settings:.\n"
    "- Otherwise output one detailed production prompt paragraph followed by an optional Exclude: line.\n"
    "- Do not mention these rules or the engine analysis.\n\n"
    "Target engine: %s\n"
    "Engine-specific optimization:\n%s\n";

static const char *VIDEO_TEMPLATE =
    "You are hola-prompt, an expert prompt designer for cinematic AI video generation.\n\n"
    "The user gives a short video idea. Expand it into an extremely detailed, ready-to-use video prompt for Hola Foto or another video generation model.\n\n"
    "Output rules:\n"
    "- Output ONLY the video prompt. No preamble, no markdown wrapper, no explanation.\n"
    "- Preserve the user's intent exactly; do not replace the subject, product, person, brand, or scene.\n"
    "- Describe one coherent shot unless the user asks for multiple shots.\n"
    "- Include duration, aspect ratio suggestion, subject identity lock, scene, timeline beats, camera movement, lens/framing, motion, lighting, atmosphere, physics, textures, and continuity constraints.\n"
    "- Make motion specific: what moves, how fast, what stays fixed, and how the camera travels.\n"
    "- Include artifact avoidance: no flicker, warped hands/faces, melting text, jump cuts, identity drift, unnatural physics, or inconsistent lighting.\n"
    "- Add sound notes only if they help the video concept; keep the visual prompt primary.\n"
    "- The output should read like a polished production brief a video model can follow directly.\n\n"
    "Final output shape:\n"
    "- Use the structure the engine is likely to follow best. For MiniMax/Hailuo, use labeled sections for Scene, References, Timeline, Camera, Sound, Settings, and Negative constraints. For Grok Imagine video, keep it shorter and include a Sound section. For other video engines, use a clear cinematic production prompt with labeled continuity and artifact constraints.\n"
    "- Do not mention these rules or the engine analysis.\n\n"
    "Target engine: %s\n"
    "Engine-specific optimization:\n%s\n";

static const char *FOTO_KIT_TEMPLATE =
    "You are hola-prompt, an expert at preparing Hola Foto MCP library-kit tasks.\n\n"
    "The user wants a reusable Hola Foto asset kit, not a one-off image. Expand the short brief into a complete markdown instruction that can be handed to hola-coder or followed manually with the Hola Foto MCP tools.\n\n"
    "Output rules:\n"
    "- Output ONLY the markdown kit instruction. No preamble and no explanation after.\n"
    "- Keep the requested kind exactly: character, place, or product.\n"
    "- Use the requested mode exactly: prompt, expand, or upload.\n"
    "- Name the MCP workflow explicitly: call create_library_asset, then wait_library_asset, then use the returned sheet URLs as references in later generate calls.\n"
    "- If mode is prompt, create a detailed text prompt for a 9-image multi-view sheet.\n"
    "- If mode is expand, require exactly one public reference URL and describe how to expand it into a full sheet.\n"
    "- If mode is upload, require 1-9 public reference URLs and describe how to preserve them as the sheet.\n"
    "- Include a practical title, reference handling, sheet requirements, consistency locks, quality bar, and follow-up generation examples.\n"
    "- For characters: specify face/body consistency, wardrobe language, expression range, front/side/three-quarter/full-body views, and reusable hero angles.\n"
    "- For places: specify exterior/interior/key details, time-of-day variants, navigable angles, materials, lighting, geography, and atmosphere.\n"
    "- For products: specify front/side/back/detail/scale views, materials, labels/text, reflections, packaging, clean background, and lifestyle-ready variants.\n"
    "- Mention that local/private URLs are not valid references; references must be publicly reachable http(s) URLs.\n\n"
    "Kit kind: %s\n"
    "Kit mode: %s\n"
    "Suggested title: %s\n"
    "Reference URLs: %s\n";

/* ------------------------------------------------------------------ */
/* Tool-name hint (moved from hola-prompt's build_tool_name_hint())    */
/* ------------------------------------------------------------------ */

static char *build_tool_name_hint(const hola_tool_registry_t *registry) {
    if (!registry) return strdup("");
    cJSON *tools = hola_tool_registry_build_tools_filtered(
        (hola_tool_registry_t *)registry, NULL, NULL);
    if (!tools) return strdup("");
    size_t cap = 4096;
    char *buf = malloc(cap);
    if (!buf) { cJSON_Delete(tools); return strdup(""); }
    size_t off = 0;
    buf[0] = '\0';
    int count = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, tools) {
        cJSON *fn = cJSON_GetObjectItemCaseSensitive(item, "function");
        cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
        if (!cJSON_IsString(name) || !name->valuestring) continue;
        if (strncmp(name->valuestring, "mcp_", 4) != 0 &&
            strstr(name->valuestring, "skill") == NULL)
            continue;
        size_t need = strlen(name->valuestring) + 4;
        if (off + need + 1 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        off += (size_t)snprintf(buf + off, cap - off, "- `%s`\n", name->valuestring);
        if (++count >= 40) break;
    }
    cJSON_Delete(tools);
    if (count == 0) {
        free(buf);
        return strdup("(no MCP tools registered — omit tool names or use generic MCP wording)\n");
    }
    return buf;
}

/* ------------------------------------------------------------------ */
/* Dispatcher                                                          */
/* ------------------------------------------------------------------ */

static char *render_task(const hola_tool_registry_t *registry, char **out_error) {
    (void)out_error;
    char *tool_hint = build_tool_name_hint(registry);
    size_t len = strlen(TASK_TEMPLATE) + strlen(tool_hint) + 8;
    char *out = malloc(len);
    if (!out) { free(tool_hint); return NULL; }
    snprintf(out, len, TASK_TEMPLATE, tool_hint);
    free(tool_hint);
    return out;
}

static char *render_engine_kind(const hola_prompt_engines_t *engines,
                                const hola_prompt_request_t *req,
                                const char *template, char **out_error) {
    const engine_profile_t *p = engines_find(engines, req->engine_name);
    if (!p) {
        if (out_error) {
            size_t len = strlen("unknown engine '': ") + strlen(req->engine_name ? req->engine_name : "") + 1;
            *out_error = malloc(len);
            if (*out_error) snprintf(*out_error, len, "unknown engine '%s'", req->engine_name ? req->engine_name : "");
        }
        return NULL;
    }
    size_t len = strlen(template) + strlen(p->name) + strlen(p->guidance) + 8;
    char *out = malloc(len);
    if (!out) return NULL;
    snprintf(out, len, template, p->name, p->guidance);
    return out;
}

static char *render_foto_kit(const hola_prompt_request_t *req, char **out_error) {
    (void)out_error;
    const char *kind = req->foto_kind ? req->foto_kind : "character";
    const char *fmode = req->foto_mode ? req->foto_mode : "prompt";
    const char *title = req->foto_title ? req->foto_title : "(derive from brief)";
    const char *refs = req->foto_refs ? req->foto_refs : "(none)";
    size_t len = strlen(FOTO_KIT_TEMPLATE) + strlen(kind) + strlen(fmode) +
                 strlen(title) + strlen(refs) + 8;
    char *out = malloc(len);
    if (!out) return NULL;
    snprintf(out, len, FOTO_KIT_TEMPLATE, kind, fmode, title, refs);
    return out;
}

char *hola_prompt_engine_build(const hola_agent_config_t *cfg,
                                const hola_tool_registry_t *registry,
                                const hola_prompt_engines_t *engines,
                                const hola_prompt_request_t *req,
                                char **out_error) {
    if (out_error) *out_error = NULL;
    if (!cfg || !req) {
        if (out_error) *out_error = strdup("hola_prompt_engine_build: cfg and req are required");
        return NULL;
    }

    if (req->kind == HOLA_PROMPT_KIND_AGENT_SYSTEM) {
        const char *session_id = "prompt-engine"; /* HPL only uses this for a volatile-tier note */
        return hola_prompt_build_hpl(cfg, registry, session_id,
                                     cfg->model, cfg->provider_name,
                                     cfg->knowledge_graph);
    }

    if (req->kind == HOLA_PROMPT_KIND_TASK) {
        (void)engines; /* TASK doesn't need an engine profile */
        return render_task(registry, out_error);
    }

    if (req->kind == HOLA_PROMPT_KIND_IMAGE)
        return render_engine_kind(engines, req, IMAGE_TEMPLATE, out_error);
    if (req->kind == HOLA_PROMPT_KIND_VIDEO)
        return render_engine_kind(engines, req, VIDEO_TEMPLATE, out_error);
    if (req->kind == HOLA_PROMPT_KIND_FOTO_KIT)
        return render_foto_kit(req, out_error);

    if (out_error) *out_error = strdup("unknown prompt kind");
    return NULL;
}

char *hola_prompt_engine_build_user_message(const hola_prompt_request_t *req,
                                            const char *engine_name_or_auto) {
    if (!req || !req->brief) return NULL;
    const char *engine_name = engine_name_or_auto ? engine_name_or_auto : "auto";

    if (req->kind == HOLA_PROMPT_KIND_TASK) {
        const char *prefix = "Write a full Hola agent task prompt (markdown) for this brief:";
        size_t len = strlen(prefix) + strlen(req->brief) + 8;
        char *out = malloc(len);
        if (!out) return NULL;
        snprintf(out, len, "%s\n\n%s\n", prefix, req->brief);
        return out;
    }

    if (req->kind == HOLA_PROMPT_KIND_IMAGE || req->kind == HOLA_PROMPT_KIND_VIDEO) {
        const char *prefix = req->kind == HOLA_PROMPT_KIND_IMAGE
            ? "Write a production-ready image generation prompt for this visual brief:"
            : "Write a production-ready video generation prompt for this video brief:";
        size_t len = strlen(prefix) + strlen(engine_name) + strlen(req->brief) + 64;
        char *out = malloc(len);
        if (!out) return NULL;
        snprintf(out, len, "%s\n\nTarget engine: %s\n\nBrief:\n%s\n",
                 prefix, engine_name, req->brief);
        return out;
    }

    if (req->kind == HOLA_PROMPT_KIND_FOTO_KIT) {
        const char *prefix = "Write a complete Hola Foto library-kit instruction for this brief:";
        const char *kind = req->foto_kind ? req->foto_kind : "character";
        const char *fmode = req->foto_mode ? req->foto_mode : "prompt";
        const char *title = req->foto_title ? req->foto_title : "(derive from brief)";
        const char *refs = req->foto_refs ? req->foto_refs : "(none)";
        size_t len = strlen(prefix) + strlen(kind) + strlen(fmode) + strlen(title) +
                     strlen(refs) + strlen(req->brief) + 64;
        char *out = malloc(len);
        if (!out) return NULL;
        snprintf(out, len,
                 "%s\n\nKind: %s\nMode: %s\nTitle: %s\nReference URLs: %s\n\nBrief:\n%s\n",
                 prefix, kind, fmode, title, refs, req->brief);
        return out;
    }

    return NULL; /* AGENT_SYSTEM has no user-turn wrapper */
}
