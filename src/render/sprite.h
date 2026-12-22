#ifndef RVN_RENDER_SPRITE_H
#define RVN_RENDER_SPRITE_H

#include <stddef.h>
#include <stdint.h>

#include "render/render.h"
#include "vfs/vfs.h"

#define RVN_SPRITE_DEFAULT_BUDGET_BYTES (32u * 1024u * 1024u)
#define RVN_SPRITE_MAX_BUDGET_BYTES (64u * 1024u * 1024u)
#define RVN_SPRITE_MAX_ENTRIES 4096u
#define RVN_SPRITE_MAX_NEG_ENTRIES 1024u
#define RVN_SPRITE_MAX_REG 2048
#define RVN_SPRITE_MAX_FRAME_LOADS 64u
#define RVN_SPRITE_MAX_FRAME_BYTES (1024u * 1024u)
#define RVN_SPRITE_PATH_MAX 256u

enum rvn_sprite_err {
    RVN_SPRITE_OK = 0,
    RVN_SPRITE_ERR_ARG,
    RVN_SPRITE_ERR_OOM,
    RVN_SPRITE_ERR_VFS,
    RVN_SPRITE_ERR_FORMAT,
    RVN_SPRITE_ERR_UNSUPPORTED,
    RVN_SPRITE_ERR_BUDGET
};

struct rvn_sprite {
    uint32_t w, h;
    int32_t regx, regy;
    const uint8_t *rgba;
    int32_t regz;
    const uint16_t *zbuf;
    uint8_t has_zbuf;
};

struct rvn_sprite_bound {
    uint8_t state; /* 0 = unprobed, 1 = validated renderable sprite, 2 = marker fallback */
    uint32_t w, h;
    int32_t regx, regy;
    int32_t regz;
    uint8_t has_zbuf;
    /* rvn_vfs snapshots file metadata per mount (in-place edits return RVN_VFS_ERR_IO).
     * For (vfs, vfs->mount_count, path), sprite dimensions and content are immutable
     * until a new overlay mount increments mount_count. */
    const struct rvn_vfs *vfs;
    uint32_t vfs_mounts;
    size_t fail_budget; /* nonzero when state == 2 was caused by exceeding this budget */
    uint8_t path_overlong; /* nonzero when state == 2 was recorded for a path >= RVN_SPRITE_PATH_MAX */
    char path[RVN_SPRITE_PATH_MAX]; /* normalized imagery path bound to this cache entry */
};

struct rvn_sprite_decoded {
    enum rvn_sprite_err err;
    uint8_t transient;   /* nonzero on transient OOM (retry later) */
    uint8_t want_pixels; /* 0 = bounds-only validation, 1 = decoded RGBA */
    struct rvn_sprite sprite;
    size_t bytes;
    const struct rvn_vfs *vfs;
    uint32_t vfs_mounts; /* (vfs, vfs->mount_count) observed when decoding */
    size_t budget_bytes; /* caller budget enforced during decode (SIZE_MAX on overflow) */
    char path[RVN_SPRITE_PATH_MAX]; /* normalized source path populated by rvn_sprite_decode_vfs() */
};

struct rvn_sprite_prefetch_req {
    const char *path;
    struct rvn_sprite_bound *bound;
    uint8_t want_pixels;
    /* Exact RGBA byte count (w * h * 4) when want_pixels is nonzero, or 0
     * otherwise. Async loaders can reserve capacity before allocating. */
    size_t pixel_bytes;
};

struct rvn_sprite_placement {
    int32_t x, y, z;
    uint8_t class_id;
    uint8_t flags;
    const char *imagery;                  /* NULL or "" => marker fallback */
    struct rvn_sprite_bound *bound;       /* NULL => marker fallback */
};

struct rvn_sprite_cache_stats {
    uint32_t entries, neg_entries;
    size_t used_bytes, budget_bytes;
    uint64_t hits, misses, evictions;
};

struct rvn_sprite_cache;

/* Return a description of the error code. */
const char *rvn_sprite_strerror(enum rvn_sprite_err err);

/* Create a cache with a nonzero budget up to RVN_SPRITE_MAX_BUDGET_BYTES. */
struct rvn_sprite_cache *rvn_sprite_cache_create(size_t budget_bytes);

/* Release the cache and its pixels. Safe on NULL. */
void rvn_sprite_cache_destroy(struct rvn_sprite_cache *cache);

/* Advance the frame and release prior frame pins. Safe on NULL. */
void rvn_sprite_cache_begin_frame(struct rvn_sprite_cache *cache);

/* Evict unpinned resident entries until used_bytes <= max_used_bytes (or only
 * pinned entries remain). Returns resulting used_bytes, or 0 if cache is NULL. */
size_t rvn_sprite_cache_trim(struct rvn_sprite_cache *cache, size_t max_used_bytes);

void rvn_sprite_decode_vfs(const struct rvn_vfs *vfs, const char *path,
                           size_t budget_bytes, int decode_pixels,
                           struct rvn_sprite_decoded *out);
void rvn_sprite_decoded_free(struct rvn_sprite_decoded *d);

/* Release previous-frame pins and pin resident sprites visible in the current
 * view (up to sprite_cap in canonical placement order) without any VFS I/O or
 * decoding. Call once at frame start before rvn_sprite_cache_adopt() and
 * rvn_sprite_assemble_resident() so stationary visible sprites stay pinned
 * during adoption while scrolled-away sprites become evictable.
 * Performs no VFS I/O or decoding; reads only vfs->mount_count to detect
 * overlay mounts. Returns 0 on success or -1 on invalid arguments. */
int rvn_sprite_cache_prepare_frame(struct rvn_sprite_cache *cache,
                                   const struct rvn_vfs *vfs,
                                   const struct rvn_world_view *view,
                                   uint32_t vw, uint32_t vh,
                                   const struct rvn_sprite_placement *items,
                                   uint32_t item_count,
                                   uint32_t sprite_cap);

/* Refresh visible resident pins for the current frame without advancing
 * frame_epoch (preserving current-frame transient deferrals). Call after
 * presenting a frame before rvn_sprite_cache_trim() so draw-time pins on
 * lower-priority residents can be released for prefetch staging.
 * Pins acquired via rvn_sprite_cache_get() remain pinned until the next
 * rvn_sprite_cache_begin_frame(), rvn_sprite_cache_prepare_frame(), or
 * rvn_sprite_cache_destroy().
 * Performs no VFS I/O or decoding; reads only vfs->mount_count to detect
 * overlay mounts. Returns 0 on success or -1 on invalid arguments. */
int rvn_sprite_cache_repin_frame(struct rvn_sprite_cache *cache,
                                 const struct rvn_vfs *vfs,
                                 const struct rvn_world_view *view,
                                 uint32_t vw, uint32_t vh,
                                 const struct rvn_sprite_placement *items,
                                 uint32_t item_count,
                                 uint32_t sprite_cap);

/* For interactive resident assembly, call rvn_sprite_cache_prepare_frame()
 * once at frame start before adoption to pin visible residents and make
 * transient deferrals apply to the current frame. Adopt pixels only for
 * sprites visible in that frame. Adopted pixels are pinned for the current
 * frame so newly adopted visible sprites cannot evict each other before
 * rvn_sprite_assemble_resident(). If rvn_sprite_cache_prepare_frame() was called
 * for the current frame, adoption honors frame reservations so unreserved
 * decodes from earlier views cannot steal reserved bytes or evict unpinned
 * residents. The d->path populated by
 * rvn_sprite_decode_vfs() must match path after folding case and separators.
 * If d->path is missing or mismatched, frees d and returns -1 without
 * modifying the cache or bound. */
int rvn_sprite_cache_adopt(struct rvn_sprite_cache *cache,
                           const struct rvn_vfs *vfs,
                           const char *path,
                           struct rvn_sprite_bound *bound,
                           struct rvn_sprite_decoded *d);

/* Resolve the VFS entry for an imagery path with an optional state/frame selector. */
int rvn_sprite_vfs_base_path(const struct rvn_vfs *vfs, const char *path,
                             char out_base[RVN_SPRITE_PATH_MAX]);

/* Probe sprite dimensions and registration origin and validate the payload
 * without allocating RGBA bytes (out->rgba is NULL on success).
 * Valid sprites have dimensions 1..RVN_CGSR_MAX_DIM (4096) and registration
 * origin |regx|, |regy| <= RVN_SPRITE_MAX_REG (2048). */
enum rvn_sprite_err rvn_sprite_probe_vfs(const struct rvn_vfs *vfs,
                                         const char *path,
                                         struct rvn_sprite *out);

/* Probe an imagery path into *out for a cache with budget_bytes.
 * Valid sprites have dimensions 1..RVN_CGSR_MAX_DIM (4096) and registration
 * origin |regx|, |regy| <= RVN_SPRITE_MAX_REG (2048).
 * Validates pixel payload without allocating RGBA bytes. Sets out->state = 1
 * when valid and w*h*4 <= budget_bytes, or out->state = 2 for missing/empty/
 * invalid/unsupported/oversized imagery and returns RVN_SPRITE_OK in either
 * case. Returns RVN_SPRITE_ERR_ARG on NULL vfs/out or zero budget_bytes.
 * On transient RVN_SPRITE_ERR_OOM,
 * leaves *out untouched so callers can retry later. */
enum rvn_sprite_err rvn_sprite_bound_probe(const struct rvn_vfs *vfs,
                                           const char *path,
                                           size_t budget_bytes,
                                           struct rvn_sprite_bound *out);

/* Synchronous headless/offline frame assembly. Uses exact registration-aware
 * viewport bounds matching rvn_scene_compose().
 * Cold VFS reads, parses, and decodes are paced per frame by
 * RVN_SPRITE_MAX_FRAME_LOADS, RVN_SPRITE_MAX_FRAME_BYTES (checked before
 * starting additional reads or decodes; at least one cold asset per frame is
 * permitted for forward progress on large sprites).
 * With sprite_cap > 0, if the exact clipped rect of a validated renderable
 * sprite (state == 1, CGSR pixel payload already verified) lies completely
 * outside the viewport, it draws zero pixels even when resident. Its anchor
 * marker is intentionally suppressed.
 * With sprite_cap == 0, produces a marker-only frame without sprite-rect culling.
 * Deferred unprobed entities (state == 0) fall back to onscreen markers until
 * their bounds resolve.
 * Calls rvn_sprite_cache_begin_frame(cache). Returns 0 on success or -1 on
 * invalid arguments. */
int rvn_sprite_assemble_frame(struct rvn_sprite_cache *cache,
                              const struct rvn_vfs *vfs,
                              const struct rvn_world_view *view,
                              uint32_t vw, uint32_t vh,
                              const struct rvn_sprite_placement *items,
                              uint32_t item_count,
                              struct rvn_world_sprite *sprites,
                              uint32_t sprite_cap,
                              uint32_t *out_sprite_count,
                              struct rvn_world_marker *markers,
                              uint32_t marker_cap,
                              uint32_t *out_marker_count);

/* Non-blocking interactive presentation path. Performs zero VFS reads, parses,
 * or decodes and performs no VFS I/O or decoding, reading only vfs->mount_count
 * to detect overlay mounts.
 * Call rvn_sprite_cache_prepare_frame() once at frame start before adoption
 * and assembly to refresh visible resident pins and apply transient deferrals
 * to the current frame. Assembly pins the sprites it emits.
 * Requests bounds-only probes (want_pixels = 0) for unprobed state == 0
 * placements and full pixel decodes (want_pixels = 1) only for validated
 * state == 1 placements confirmed to overlap the viewport.
 * With sprite_cap > 0, if the exact clipped rect of a validated renderable
 * sprite (state == 1, CGSR pixel payload already verified) lies completely
 * outside the viewport, it draws zero pixels even when resident. Its anchor
 * marker is intentionally suppressed.
 * With sprite_cap == 0, produces a marker-only frame without sprite-rect culling.
 * Deferred unprobed entities (state == 0) fall back to onscreen markers until
 * their bounds resolve.
 */
int rvn_sprite_assemble_resident(struct rvn_sprite_cache *cache,
                                 const struct rvn_vfs *vfs,
                                 const struct rvn_world_view *view,
                                 uint32_t vw, uint32_t vh,
                                 const struct rvn_sprite_placement *items,
                                 uint32_t item_count,
                                 struct rvn_world_sprite *sprites,
                                 uint32_t sprite_cap,
                                 uint32_t *out_sprite_count,
                                 struct rvn_world_marker *markers,
                                 uint32_t marker_cap,
                                 uint32_t *out_marker_count,
                                 struct rvn_sprite_prefetch_req *reqs,
                                 uint32_t req_cap,
                                 uint32_t *out_req_count);

/* Pixels remain valid until the next begin_frame or destroy. Errors leave out unchanged.
 * Entries are keyed by (vfs, vfs->mount_count, path). Keep each referenced VFS
 * alive while cached and do not reuse its pointer for a distinct archive or directory.
 */
enum rvn_sprite_err rvn_sprite_cache_get(struct rvn_sprite_cache *cache,
                                         const struct rvn_vfs *vfs,
                                         const char *path, struct rvn_sprite *out);

/* Check whether (vfs, vfs->mount_count, path) is resident in cache without
 * pinning, reordering LRU, updating stats, or performing VFS I/O. Returns 1
 * if resident (copying metrics into *out when non-NULL), or 0 otherwise. */
int rvn_sprite_cache_peek(const struct rvn_sprite_cache *cache,
                          const struct rvn_vfs *vfs,
                          const char *path, struct rvn_sprite *out);

/* Copy cache statistics. Return 0 on success or -1 for a NULL argument. */
int rvn_sprite_cache_stats(const struct rvn_sprite_cache *cache,
                           struct rvn_sprite_cache_stats *out);

#endif
