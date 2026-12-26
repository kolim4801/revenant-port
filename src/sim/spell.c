/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/spell.h"
#include "core/core.h"
#include "fmt/def.h"
#include "vfs/vfs.h"

#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct spell_define { char name[48]; int64_t val; };

static unsigned char spell_fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + 'a' - 'A') : c;
}

static int spell_eq(const char *a, const char *b)
{
    while (*a && spell_fold(*a) == spell_fold(*b)) { ++a; ++b; }
    return spell_fold(*a) == spell_fold(*b);
}

static int spell_contains(const char *name, const char *needle)
{
    for (; *name; ++name) {
        const char *a = name, *b = needle;
        while (*a && *b && spell_fold((unsigned char)*a) == spell_fold((unsigned char)*b)) {
            ++a;
            ++b;
        }
        if (!*b) return 1;
    }
    return 0;
}

static size_t spell_trim(const char **name)
{
    while (isspace((unsigned char)**name))
        ++*name;
    size_t len = strlen(*name);
    while (len && isspace((unsigned char)(*name)[len - 1]))
        --len;
    return len;
}

static int spell_name_eq(const char *a, const char *b)
{
    size_t len = spell_trim(&a);
    if (len != spell_trim(&b))
        return 0;
    for (size_t i = 0; i < len; ++i) {
        if (spell_fold((unsigned char)a[i]) != spell_fold((unsigned char)b[i]))
            return 0;
    }
    return 1;
}

static const char *spell_tok(const struct rvn_def *d, const struct rvn_def_node *n,
                             uint32_t i)
{
    return i < n->tok_count ? rvn_def_tok_text(d, n->first_tok + i) : "";
}

static void spell_copy(char *dst, size_t cap, const char *src)
{
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    memset(dst + len, 0, cap - len);
}

static int32_t spell_clamp(int64_t value, int32_t low, int32_t high)
{
    if (value < low) return low;
    if (value > high) return high;
    return (int32_t)value;
}

static int64_t spell_expr(const struct rvn_def *d, const struct rvn_def_node *n,
                          uint32_t *i, uint32_t end, const struct spell_define *defs,
                          size_t count, unsigned prec)
{
    const char *s = spell_tok(d, n, *i);
    if (*i >= end) return 0;
    ++*i;
    int64_t val = 0;
    if (!strcmp(s, "-") || !strcmp(s, "+")) {
        int negate = *s == '-';
        while (*i < end) {
            s = spell_tok(d, n, *i);
            if (strcmp(s, "-") && strcmp(s, "+")) break;
            negate ^= *s == '-';
            ++*i;
        }
        val = spell_expr(d, n, i, end, defs, count, 4);
        if (negate && val != INT64_MIN) val = -val;
    } else {
        const char *digits = s + (*s == '-' || *s == '+');
        char *tail;
        val = strtoll(s, &tail, digits[0] == '0' &&
                      (digits[1] == 'x' || digits[1] == 'X') ? 16 : 10);
        if (tail == s || *tail) {
            val = 0;
            for (size_t j = count; j > 0; --j) {
                if (spell_eq(s, defs[j - 1].name)) { val = defs[j - 1].val; break; }
            }
        }
    }
    while (*i < end) {
        s = spell_tok(d, n, *i);
        unsigned op = !strcmp(s, "|") ? 1 : !strcmp(s, "^") ? 2 : !strcmp(s, "&") ? 3 : 0;
        if (op < prec) break;
        ++*i;
        int64_t rhs = spell_expr(d, n, i, end, defs, count, op + 1);
        if (op == 1) val |= rhs;
        else if (op == 2) val ^= rhs;
        else val &= rhs;
    }
    return val;
}

void rvn_spell_catalog_init(struct rvn_spell_catalog *cat)
{
    if (!cat) return;
    *cat = (struct rvn_spell_catalog){0};
}

void rvn_spell_catalog_free(struct rvn_spell_catalog *cat)
{
    if (!cat) return;
    free(cat->spells);
    free(cat->variants);
    rvn_spell_catalog_init(cat);
}

#define TOK(i) spell_tok(&d, n, (i))
#define IS(i, key) spell_eq(TOK(i), (key))
#define NUM(i, end) spell_expr(&d, n, &(uint32_t){(i)}, (end), defs, count, 1)
#define COPY(field, i) spell_copy((field), sizeof(field), TOK(i))
#define CHILDREN(parent, idx) \
    for (uint32_t idx = d.nodes[parent].first_child; idx && idx < d.node_count; \
         idx = d.nodes[idx].next_sibling)

static int spell_is_define(const struct rvn_def *d, const struct rvn_def_node *n)
{
    return n->kind == RVN_DEF_NODE_STMT && n->tok_count >= 3 &&
           d->tokens[n->first_tok].kind == RVN_DEF_TOK_DIRECTIVE &&
           d->tokens[n->first_tok + 1].kind == RVN_DEF_TOK_IDENT &&
           (spell_eq(spell_tok(d, n, 0), "#define") || spell_eq(spell_tok(d, n, 0), "define")) &&
           strlen(spell_tok(d, n, 1)) < sizeof(((struct spell_define *)0)->name);
}

static int spell_load_defines(const struct rvn_def *doc, struct spell_define **out,
                              size_t *out_count)
{
    size_t capacity = 0, count = 0;
    for (uint32_t i = doc->nodes[0].first_child; i && i < doc->node_count;
         i = doc->nodes[i].next_sibling)
        capacity += spell_is_define(doc, &doc->nodes[i]);

    struct spell_define *defs = capacity ? calloc(capacity, sizeof(*defs)) : NULL;
    if (capacity && !defs) return -1;
    for (uint32_t i = doc->nodes[0].first_child; i && i < doc->node_count;
         i = doc->nodes[i].next_sibling) {
        const struct rvn_def_node *n = &doc->nodes[i];
        if (!spell_is_define(doc, n)) continue;
        spell_copy(defs[count].name, sizeof(defs[count].name), spell_tok(doc, n, 1));
        uint32_t pos = 2;
        defs[count].val = spell_expr(doc, n, &pos, n->tok_count, defs, count, 1);
        ++count;
    }
    *out = defs;
    *out_count = count;
    return 0;
}

int rvn_spell_catalog_load_buf(const uint8_t *buf, size_t len, struct rvn_spell_catalog *out)
{
    if (!buf || !out) return -1;
    struct rvn_def d;
    struct rvn_spell_catalog cat = {0};
    struct spell_define *defs = NULL;
    size_t count = 0;
    int result = -1;
    rvn_def_init(&d);
    if (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &d))
        goto done;
    if (spell_load_defines(&d, &defs, &count)) goto done;
    uint32_t spells = 0, variants = 0;
    CHILDREN(0, i) {
        const struct rvn_def_node *n = &d.nodes[i];
        if (n->kind == RVN_DEF_NODE_BLOCK && IS(0, "SPELL")) {
            ++spells;
            CHILDREN(i, j) {
                const struct rvn_def_node *n = &d.nodes[j];
                if (IS(0, "VARIANT")) ++variants;
            }
        }
    }
    if ((spells && !(cat.spells = calloc(spells, sizeof(*cat.spells)))) ||
        (variants && !(cat.variants = calloc(variants, sizeof(*cat.variants))))) goto done;

    CHILDREN(0, i) {
        const struct rvn_def_node *n = &d.nodes[i];
        if (n->kind != RVN_DEF_NODE_BLOCK || !IS(0, "SPELL")) continue;
        struct rvn_spell_def *s = &cat.spells[cat.spell_count++];
        struct rvn_spell_variant *v = NULL;
        COPY(s->name, 1);
        s->first_variant = cat.variant_count;
        CHILDREN(i, j) {
            const struct rvn_def_node *n = &d.nodes[j];
            if (IS(0, "NAME")) COPY(s->name, 1);
            else if (IS(0, "ICONNAME")) COPY(s->icon_name, 1);
            else if (IS(0, "ANIMATION")) COPY(s->anim_name, 1);
            else if (IS(0, "DESCRIPTION")) COPY(s->description, 1);
            else if (IS(0, "STATLINE")) COPY(s->statline, 1);
            else if (IS(0, "DAMAGETYPE")) s->damage_type = (int32_t)NUM(1, n->tok_count);
            else if (IS(0, "DELAY")) s->delay_ticks = (int32_t)NUM(1, n->tok_count);
            else if (IS(0, "POISONCHANCE")) s->poison_chance = (int32_t)NUM(1, n->tok_count);
            else if (IS(0, "FLAGS")) s->flags = (uint32_t)NUM(1, n->tok_count);
            else if (IS(0, "LIGHT")) {
                unsigned rgb = 0;
                for (uint32_t k = 1; k < n->tok_count;) {
                    if (IS(k, "INT") || IS(k, "MULT")) {
                        uint8_t *field = IS(k, "INT") ? &s->light_intensity : &s->light_mult;
                        if (k + 1 >= n->tok_count) break;
                        ++k;
                        *field = (uint8_t)spell_expr(&d, n, &k, n->tok_count, defs, count, 1);
                    } else if (!IS(k, "COLOR") && strcmp(TOK(k), ",") && rgb < 3) {
                        int64_t value = spell_expr(&d, n, &k, n->tok_count, defs, count, 1);
                        s->light_rgb[rgb++] = (uint8_t)spell_clamp(value, 0, 255);
                    } else {
                        ++k;
                    }
                }
            } else if (IS(0, "VARIANT")) {
                uint32_t first[12] = {1}, end[12], col = 0;
                for (uint32_t k = 1; k < n->tok_count; ++k) {
                    if (d.tokens[n->first_tok + k].kind != RVN_DEF_TOK_PUNCT ||
                        strcmp(TOK(k), ",")) continue;
                    if (col == 11) goto done;
                    end[col++] = k;
                    first[col] = k + 1;
                }
                if (col != 11) goto done;
                end[col] = n->tok_count;
                v = &cat.variants[cat.variant_count++];
                v->spell_idx = (int32_t)(cat.spell_count - 1);
                ++s->variant_count;
                if (first[0] < end[0]) COPY(v->name, first[0]);
                if (first[2] < end[2]) COPY(v->talismans, first[2]);
                if (first[3] < end[3]) COPY(v->effect_name, first[3]);
#define COL(k) NUM(first[k], end[k])
                v->variant_type = (int32_t)COL(1);
                v->mana_cost = (int32_t)COL(4);
                v->wait_ticks = (int32_t)COL(5);
                v->min_dmg = (int32_t)COL(6);
                v->max_dmg = (int32_t)COL(7);
                v->req_skill = (int32_t)COL(8);
                v->height = (int32_t)COL(9);
                v->facing_req = (uint8_t)COL(10);
                v->loop_ticks = (int32_t)COL(11);
#undef COL
            } else if (v && n->kind == RVN_DEF_NODE_BLOCK && IS(0, "CONTROLDATA")) {
                CHILDREN(j, k) {
                    const struct rvn_def_node *n = &d.nodes[k];
                    if (IS(0, "PATTERN")) COPY(v->pattern, 1);
                    else if (IS(0, "IMAGERY") && n->tok_count > 1) COPY(v->imagery, 1);
                    else if ((IS(0, "PLAY") || IS(0, "PLAYONCE")) && n->tok_count > 1) COPY(v->play_sfx, 1);
                    else if (IS(0, "RADIUS")) v->radius = (int32_t)NUM(1, n->tok_count);
                    else if (IS(0, "HITS")) v->hits = (int32_t)NUM(1, n->tok_count);
                    else if (IS(0, "WAIT") && n->tok_count > 1) v->wait_delay = (int32_t)NUM(1, n->tok_count);
                    else if (IS(0, "RANGEDAMAGE") && n->tok_count >= 3) {
                        v->range_dmg_radius = (int32_t)NUM(1, 2);
                        v->range_dmg_ticks = (int32_t)NUM(2, n->tok_count);
                    }
                    else if (IS(0, "DURATION") && n->tok_count > 1) {
                        int64_t dv = NUM(1, n->tok_count);
                        v->duration_ticks = dv > 0 ? (uint32_t)spell_clamp(dv, 0, 100000) : 0u;
                    } else if (IS(0, "POS") && n->tok_count >= 4) {
                        v->pos_x = (int16_t)spell_clamp(NUM(1, 2), -4096, 4096);
                        v->pos_y = (int16_t)spell_clamp(NUM(2, 3), -4096, 4096);
                        v->pos_z = (int16_t)spell_clamp(NUM(3, n->tok_count), -4096, 4096);
                    } else if (IS(0, "HITTARGET")) v->hit_target = n->tok_count > 1 ? NUM(1, n->tok_count) != 0 : 1u;
                    else if (IS(0, "FOLLOW")) v->follow = n->tok_count > 1 ? NUM(1, n->tok_count) != 0 : 1u;
                    else if (IS(0, "ONCASTER")) v->on_caster = n->tok_count > 1 ? NUM(1, n->tok_count) != 0 : 1u;
                    else if (IS(0, "ATTACH")) v->attach = 1u;
                    else if (IS(0, "ATTACHMULTIPLE")) {
                        v->attach_multiple = 1u;
                        if (n->tok_count > 1) COPY(v->attach_bone_a, 1);
                        if (n->tok_count > 2) COPY(v->attach_bone_b, 2);
                    }
                    else if (IS(0, "MULTIPLETARGETS")) v->multiple_targets = 1u;
                }
            }
        }
    }
    rvn_spell_catalog_free(out);
    *out = cat;
    rvn_spell_catalog_init(&cat);
    result = 0;
done:
    free(defs);
    rvn_def_free(&d);
    rvn_spell_catalog_free(&cat);
    return result;
}

int rvn_spell_catalog_load_vfs(const struct rvn_vfs *vfs, const char *path,
                              struct rvn_spell_catalog *out)
{
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!vfs || !path || !out ||
        rvn_vfs_read(vfs, path, RVN_VFS_HARD_MAX_READ, &buf, &len) != RVN_VFS_OK)
        return -1;
    int result = rvn_spell_catalog_load_buf(buf, len, out);
    free(buf);
    return result;
}

static void spell_normalize_imagery(const char *raw, char *out, size_t cap)
{
    size_t i = 0;
    if (!raw || !*raw || !cap) {
        if (cap) out[0] = 0;
        return;
    }
    const char *prefix = "";
    if (strncmp(raw, "Imagery/", 8) && strncmp(raw, "imagery/", 8) &&
        strncmp(raw, "Imagery\\", 8) && strncmp(raw, "imagery\\", 8))
        prefix = "Imagery/";
    while (*prefix && i + 1 < cap) out[i++] = *prefix++;
    while (*raw && i + 1 < cap) {
        char c = *raw++;
        out[i++] = (c == '\\') ? '/' : c;
    }
    out[i] = 0;
}

int rvn_spell_resolve_vfx(const struct rvn_spell_def *s_opt,
                          const struct rvn_spell_variant *v_opt,
                          const char *fallback_name_opt,
                          char *out_path, size_t cap,
                          enum rvn_spell_vfx_mode *out_mode)
{
    static const struct {
        const char *key;
        const char *path;
        enum rvn_spell_vfx_mode mode;
    } table[] = {
        {"fireflash", "Imagery/Magic/fireflash.i3d", RVN_SPELL_VFX_NORMAL},
        {"fireball", "Imagery/Magic/fireball.i3d", RVN_SPELL_VFX_PROJECTILE},
        {"napalm", "Imagery/Magic/fireball.i3d", RVN_SPELL_VFX_PROJECTILE},
        {"lightstrip", "Imagery/Magic/newlightstrip.i3d", RVN_SPELL_VFX_BEAM},
        {"electric bolt", "Imagery/Magic/newlightstrip.i3d", RVN_SPELL_VFX_BEAM},
        {"lightning", "Imagery/Magic/newlightstrip.i3d", RVN_SPELL_VFX_BEAM},
        {"icebolt", "Imagery/Magic/icebolt.i3d", RVN_SPELL_VFX_PROJECTILE},
        {"heal", "Imagery/Magic/heal.i3d", RVN_SPELL_VFX_CASTER},
        {"createfood", "Imagery/Magic/createfood.i3d", RVN_SPELL_VFX_CASTER},
        {"streamer", "Imagery/Magic/streamer.i3d", RVN_SPELL_VFX_NORMAL},
        {"quicksand", "Imagery/Magic/quick.I3D", RVN_SPELL_VFX_NORMAL},
        {"regeneration", "Imagery/Magic/regen.i3d", RVN_SPELL_VFX_CASTER},
        {"dexterity", "Imagery/Magic/dexterity.I3D", RVN_SPELL_VFX_CASTER},
        {"funnel", "Imagery/Magic/funnel.i3d", RVN_SPELL_VFX_NORMAL},
        {"tornado", "Imagery/Magic/tornado.i3d", RVN_SPELL_VFX_NORMAL},
        {"paralize1", "Imagery/Magic/paralize.i3d", RVN_SPELL_VFX_NORMAL},
        {"firewind", "Imagery/Magic/firewind.i3d", RVN_SPELL_VFX_NORMAL},
        {"firecone", "Imagery/Magic/firecone.i3d", RVN_SPELL_VFX_NORMAL},
        {"teleporter", "Imagery/Magic/teleportation.I3D", RVN_SPELL_VFX_CASTER},
        {"manadrain", "Imagery/Magic/manadrain.i3d", RVN_SPELL_VFX_NORMAL},
        {"invisible", "Imagery/Magic/invisible.i3d", RVN_SPELL_VFX_CASTER},
        {"rockstorm", "Imagery/Magic/rocks.i3d", RVN_SPELL_VFX_NORMAL},
        {"blast", "Imagery/Magic/blast.I3D", RVN_SPELL_VFX_NORMAL},
        {"cataclysm", "Imagery/Magic/cataclysm.i3d", RVN_SPELL_VFX_NORMAL},
        {"aura", "Imagery/Magic/aura.i3d", RVN_SPELL_VFX_CASTER},
        {"fizzle", "Imagery/Magic/fizzle.i3d", RVN_SPELL_VFX_CASTER},
        {"jhagaattack", "Imagery/Magic/jattack.I3D", RVN_SPELL_VFX_NORMAL},
        {"dragonattack", "Imagery/Magic/firecone.i3d", RVN_SPELL_VFX_NORMAL},
        {"shriek", "Imagery/Magic/shriek.i3d", RVN_SPELL_VFX_CASTER},
        {"puke", "Imagery/Magic/puke.i3d", RVN_SPELL_VFX_NORMAL},
        {"yfireball", "Imagery/Magic/Yfireball.I3D", RVN_SPELL_VFX_PROJECTILE},
        {"yfirewind", "Imagery/Magic/YFirewind.I3D", RVN_SPELL_VFX_NORMAL},
        {"ycataclysm", "Imagery/Magic/YCataclysm.I3D", RVN_SPELL_VFX_NORMAL},
        {"ymanadrain", "Imagery/Magic/ymanadrain.i3d", RVN_SPELL_VFX_NORMAL},
        {"ytelekinesis", "Imagery/Magic/yenergy.I3D", RVN_SPELL_VFX_NORMAL},
        {"maelstrom", "Imagery/Magic/maelstrom.I3D", RVN_SPELL_VFX_NORMAL},
        {"poison", "Imagery/Magic/poisoncloud.I3D", RVN_SPELL_VFX_NORMAL},
        {"meteor", "Imagery/Magic/comet.I3D", RVN_SPELL_VFX_NORMAL},
        {"comet", "Imagery/Magic/comet.I3D", RVN_SPELL_VFX_NORMAL},
        {"burn", "Imagery/Magic/burnbabyburn.i3d", RVN_SPELL_VFX_CASTER},
        {"appear", "Imagery/Magic/appear.I3D", RVN_SPELL_VFX_NORMAL},
        {"gvortex", "Imagery/Magic/gvortex.I3D", RVN_SPELL_VFX_NORMAL},
        {"irisflare", "Imagery/Misc/irisflare.i3d", RVN_SPELL_VFX_NORMAL},
        {"jtele", "Imagery/Magic/jtele.i3d", RVN_SPELL_VFX_NORMAL},
        {"jteled", "Imagery/Magic/jteled.i3d", RVN_SPELL_VFX_NORMAL},
        {"iced", "Imagery/Magic/Iced.i3d", RVN_SPELL_VFX_NORMAL},
        {"combatflash", "Imagery/Misc/Impact.i3d", RVN_SPELL_VFX_NORMAL},
        {"redfont", "Imagery/Magic/redfont.i3d", RVN_SPELL_VFX_NORMAL},
        {"cyanfont", "Imagery/Magic/cyanfont.i3d", RVN_SPELL_VFX_NORMAL},
        {"nakrnoth", "Imagery/Magic/nakrnoth.i3d", RVN_SPELL_VFX_NORMAL},
        {"ymaelstrom", "Imagery/Magic/ymaelstrom.i3d", RVN_SPELL_VFX_NORMAL},
        {"spiderpoison", "Imagery/Magic/poisoncloud.I3D", RVN_SPELL_VFX_NORMAL},
        {"priest fire flash", "Imagery/Magic/fireflash.i3d", RVN_SPELL_VFX_NORMAL},
        {"priest bolt", "Imagery/Magic/newlightstrip.i3d", RVN_SPELL_VFX_BEAM},
        {"priest fireball", "Imagery/Magic/fireball.i3d", RVN_SPELL_VFX_PROJECTILE},
        {"priest fire wind", "Imagery/Magic/firewind.i3d", RVN_SPELL_VFX_NORMAL},
        {"priest tornado", "Imagery/Magic/tornado.i3d", RVN_SPELL_VFX_NORMAL},
        {"priest ice bolt", "Imagery/Magic/icebolt.i3d", RVN_SPELL_VFX_PROJECTILE},
        {"priest ice storm", "Imagery/Magic/icebolt.i3d", RVN_SPELL_VFX_PROJECTILE},
        {"priest napalm", "Imagery/Magic/fireball.i3d", RVN_SPELL_VFX_PROJECTILE},
        {"priest meteor storm", "Imagery/Magic/comet.I3D", RVN_SPELL_VFX_NORMAL},
        {"priest heal", "Imagery/Magic/heal.i3d", RVN_SPELL_VFX_CASTER},
        {"highpriest heal", "Imagery/Magic/heal.i3d", RVN_SPELL_VFX_CASTER},
        {"priest aura", "Imagery/Magic/aura.i3d", RVN_SPELL_VFX_CASTER},
        {"priest invisibility", "Imagery/Magic/invisible.i3d", RVN_SPELL_VFX_CASTER},
        {"priest mana drain", "Imagery/Magic/manadrain.i3d", RVN_SPELL_VFX_NORMAL}
    };
    if (!out_path || !cap) return -1;
    out_path[0] = 0;
    const int on_caster = v_opt && v_opt->on_caster;
    if (out_mode) *out_mode = on_caster ? RVN_SPELL_VFX_CASTER : RVN_SPELL_VFX_NORMAL;

    const int has_imagery = v_opt && v_opt->imagery[0];
    if (has_imagery) {
        spell_normalize_imagery(v_opt->imagery, out_path, cap);
        if (on_caster || !out_mode) return 0;
    }
    const char *keys[4] = {
        v_opt && v_opt->effect_name[0] ? v_opt->effect_name : NULL,
        v_opt && v_opt->name[0] ? v_opt->name : NULL,
        s_opt && s_opt->name[0] ? s_opt->name : NULL,
        fallback_name_opt && fallback_name_opt[0] ? fallback_name_opt : NULL
    };
    for (unsigned k = 0; k < 4u; ++k) {
        if (!keys[k]) continue;
        for (size_t i = 0; i < sizeof table / sizeof table[0]; ++i) {
            if (spell_name_eq(keys[k], table[i].key)) {
                if (!has_imagery) spell_copy(out_path, cap, table[i].path);
                if (out_mode && !on_caster) *out_mode = table[i].mode;
                return 0;
            }
        }
    }
    if (has_imagery) {
        const char *basename = v_opt->imagery;
        for (const char *p = basename; *p; ++p) {
            if (*p == '/' || *p == '\\') basename = p + 1;
        }
        char stem[sizeof v_opt->imagery];
        spell_copy(stem, sizeof stem, basename);
        char *ext = strrchr(stem, '.');
        if (ext && spell_eq(ext, ".i3d")) *ext = '\0';
        for (size_t i = 0; i < sizeof table / sizeof table[0]; ++i) {
            if (spell_eq(stem, table[i].key) ||
                spell_eq(basename, strrchr(table[i].path, '/') + 1)) {
                *out_mode = table[i].mode;
                break;
            }
        }
        return 0;
    }
    spell_copy(out_path, cap, "Imagery/Magic/fireflash.i3d");
    return 0;
}

int32_t rvn_spell_find_variant_by_name(const struct rvn_spell_catalog *cat,
                                      const char *name)
{
    if (!cat || !cat->variants || !name || !spell_trim(&name))
        return -1;
    for (uint32_t i = 0; i < cat->variant_count && i <= INT32_MAX; ++i) {
        if (spell_name_eq(cat->variants[i].name, name))
            return (int32_t)i;
    }
    if (!cat->spells)
        return -1;
    for (uint32_t i = 0; i < cat->variant_count && i <= INT32_MAX; ++i) {
        int32_t spell_idx = cat->variants[i].spell_idx;
        if (spell_idx >= 0 && (uint32_t)spell_idx < cat->spell_count &&
            spell_name_eq(cat->spells[spell_idx].name, name))
            return (int32_t)i;
    }
    return -1;
}

int rvn_spell_is_summon_name(const char *spell_name, char *out_char_name, size_t cap)
{
    static const char prefix[] = "summon";
    if (!spell_name || !out_char_name || !cap)
        return 0;
    for (size_t i = 0; i < sizeof prefix - 1; ++i) {
        if (spell_fold((unsigned char)*spell_name++) != (unsigned char)prefix[i])
            return 0;
    }
    size_t len = spell_trim(&spell_name);
    if (!len)
        return 0;
    if (len >= cap)
        len = cap - 1;
    memmove(out_char_name, spell_name, len);
    out_char_name[len] = '\0';
    return 1;
}

int32_t rvn_spell_resolve_talismans(const struct rvn_spell_catalog *cat,
                                    const char *code, int32_t invoke_skill)
{
    if (!cat || !code) return -1;
    for (uint32_t i = 0; i < cat->variant_count && i <= INT32_MAX; ++i) {
        const struct rvn_spell_variant *v = &cat->variants[i];
        if (spell_eq(v->talismans, code)) return invoke_skill >= v->req_skill ? (int32_t)i : -1;
    }
    return -1;
}

uint64_t rvn_spell_catalog_hash(const struct rvn_spell_catalog *cat)
{
    if (!cat) return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, cat->spell_count);
    rvn_hash_u32(&hash, cat->variant_count);
#define STR(field) rvn_hash_bytes(&hash, (const uint8_t *)(field), sizeof(field))
#define U32(field) rvn_hash_u32(&hash, (uint32_t)(field))
#define BYTE(field) rvn_hash_bytes(&hash, &(field), 1)
    for (uint32_t i = 0; i < cat->spell_count; ++i) {
        const struct rvn_spell_def *s = &cat->spells[i];
        STR(s->name); STR(s->icon_name); STR(s->anim_name);
        STR(s->description); STR(s->statline);
        U32(s->damage_type); U32(s->delay_ticks); U32(s->poison_chance); U32(s->flags);
        STR(s->light_rgb); BYTE(s->light_intensity); BYTE(s->light_mult);
        U32(s->first_variant); U32(s->variant_count);
    }
    for (uint32_t i = 0; i < cat->variant_count; ++i) {
        const struct rvn_spell_variant *v = &cat->variants[i];
        STR(v->name); STR(v->talismans); STR(v->effect_name); STR(v->pattern);
        U32(v->spell_idx); U32(v->variant_type); U32(v->mana_cost); U32(v->wait_ticks);
        U32(v->min_dmg); U32(v->max_dmg); U32(v->req_skill); U32(v->height);
        U32(v->loop_ticks); U32(v->radius); U32(v->hits);
        U32(v->wait_delay); U32(v->range_dmg_radius); U32(v->range_dmg_ticks);
        STR(v->attach_bone_a); STR(v->attach_bone_b);
        BYTE(v->facing_req); BYTE(v->hit_target); BYTE(v->follow);
    }
#undef BYTE
#undef U32
#undef STR
    return rvn_hash_digest(&hash);
}

void rvn_prog_rules_defaults(struct rvn_prog_rules *pr)
{
    if (pr) *pr = (struct rvn_prog_rules){0};
}

int rvn_prog_rules_load_buf(const uint8_t *buf, size_t len, struct rvn_prog_rules *out)
{
    static const char *const stat_names[RVN_STAT_COUNT] = {
        "Strength", "Constitution", "Agility", "Reflexes", "Luck", "Mind"
    };
    if (!buf || !out) return -1;

    struct rvn_def d;
    struct rvn_prog_rules tmp;
    struct spell_define *defs = NULL;
    size_t count = 0;
    int result = -1;
    rvn_prog_rules_defaults(&tmp);
    rvn_def_init(&d);
    if (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &d) ||
        spell_load_defines(&d, &defs, &count))
        goto done;

    CHILDREN(0, i) {
        const struct rvn_def_node *n = &d.nodes[i];
        if (n->kind != RVN_DEF_NODE_BLOCK) continue;
        if (IS(0, "TOHITDAMAGE")) {
            CHILDREN(i, j) {
                const struct rvn_def_node *n = &d.nodes[j];
                if (tmp.tohit_dmg_count == RVN_MAX_TOHIT_DMG) break;
                if (n->kind != RVN_DEF_NODE_STMT || !IS(0, "ENTRY")) continue;
                uint32_t pos = 1;
                int64_t margin = spell_expr(&d, n, &pos, n->tok_count, defs, count, 1);
                if (pos == 1 || pos == n->tok_count) continue;
                struct rvn_tohit_dmg_entry *entry = &tmp.tohit_dmg[tmp.tohit_dmg_count++];
                entry->min_margin = spell_clamp(margin, INT32_MIN, INT32_MAX);
                entry->dmg_pct = spell_clamp(NUM(pos, n->tok_count), INT32_MIN, INT32_MAX);
            }
        } else if (IS(0, "STATLEVEL")) {
            int stat = 0;
            while (stat < RVN_STAT_COUNT && !IS(1, stat_names[stat])) ++stat;
            if (stat == RVN_STAT_COUNT) continue;
            tmp.has_stat_table[stat] = 1;
            CHILDREN(i, j) {
                const struct rvn_def_node *n = &d.nodes[j];
                if (n->kind != RVN_DEF_NODE_STMT || !IS(0, "ENTRY")) continue;
                uint32_t pos = 1;
                int64_t level = spell_expr(&d, n, &pos, n->tok_count, defs, count, 1);
                if (pos == 1 || pos == n->tok_count || level < 0 || level > RVN_MAX_STAT_LEVEL)
                    continue;
                tmp.stat_table[stat][level] =
                    spell_clamp(NUM(pos, n->tok_count), INT32_MIN, INT32_MAX);
            }
        } else if (IS(0, "CLASS") && *TOK(1) && tmp.class_count < RVN_MAX_CLASSES) {
            struct rvn_class_rules *cls = &tmp.classes[tmp.class_count++];
            COPY(cls->name, 1);
            cls->allowed_weapons = RVN_WM_ANY;
            CHILDREN(i, j) {
                const struct rvn_def_node *n = &d.nodes[j];
                if (n->kind != RVN_DEF_NODE_STMT || n->tok_count < 2) continue;
                if (IS(0, "STATREQS") || IS(0, "SKILLMODS")) {
                    int stats = IS(0, "STATREQS");
                    int32_t *values = stats ? cls->stat_reqs : cls->skill_mods;
                    size_t slots = stats ? RVN_STAT_COUNT : RVN_SKILL_COUNT;
                    uint32_t start = 1;
                    for (size_t k = 0; k < slots && start < n->tok_count; ++k) {
                        uint32_t end = start;
                        while (end < n->tok_count && strcmp(TOK(end), ",")) ++end;
                        values[k] = spell_clamp(NUM(start, end), INT32_MIN, INT32_MAX);
                        start = end + 1;
                    }
                } else if (IS(0, "WEAPONS")) {
                    cls->allowed_weapons = (uint32_t)NUM(1, n->tok_count);
                } else {
                    int32_t *mod = NULL;
                    if (IS(0, "FATIGUEMOD")) mod = &cls->fatigue_mod;
                    else if (IS(0, "HEALTHMOD")) mod = &cls->health_mod;
                    else if (IS(0, "MANAMOD")) mod = &cls->mana_mod;
                    if (mod) *mod = spell_clamp(NUM(1, n->tok_count), INT32_MIN, INT32_MAX);
                }
            }
        }
    }

    *out = tmp;
    result = 0;
done:
    free(defs);
    rvn_def_free(&d);
    return result;
}

int rvn_prog_rules_load_vfs(const struct rvn_vfs *vfs, const char *path,
                            struct rvn_prog_rules *out)
{
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!vfs || !path || !out ||
        rvn_vfs_read(vfs, path, RVN_VFS_HARD_MAX_READ, &buf, &len) != RVN_VFS_OK)
        return -1;
    int result = rvn_prog_rules_load_buf(buf, len, out);
    free(buf);
    return result;
}

const struct rvn_class_rules *rvn_prog_find_class(const struct rvn_prog_rules *pr,
                                                  const char *name)
{
    if (!pr || !name) return NULL;
    for (uint32_t i = 0; i < pr->class_count; ++i)
        if (spell_eq(pr->classes[i].name, name)) return &pr->classes[i];
    return NULL;
}

int32_t rvn_prog_stat_mod(const struct rvn_prog_rules *pr, int stat_idx, int32_t stat_val)
{
    if (!pr || stat_idx < 0 || stat_idx >= RVN_STAT_COUNT || !pr->has_stat_table[stat_idx])
        return 0;
    return pr->stat_table[stat_idx][spell_clamp(stat_val, 0, RVN_MAX_STAT_LEVEL)];
}

void rvn_char_sheet_init(struct rvn_char_sheet *sheet, const struct rvn_prog_rules *pr,
                         const char *class_name, int32_t level)
{
    if (!sheet) return;
    *sheet = (struct rvn_char_sheet){0};
    sheet->level = spell_clamp(level, 1, RVN_MAX_STAT_LEVEL);
    spell_copy(sheet->class_name, sizeof(sheet->class_name), class_name ? class_name : "Revenant");
    sheet->xp = (int32_t)((int64_t)(sheet->level - 1) * sheet->level * 500);
    sheet->next_level_xp = (int32_t)((int64_t)sheet->level * (sheet->level + 1) * 500);

    const struct rvn_class_rules *cls = rvn_prog_find_class(pr, sheet->class_name);
    const int32_t min_stat = sheet->level == 1 && spell_eq(sheet->class_name, "Revenant") ? 10 : 4;
    for (int i = 0; i < RVN_STAT_COUNT; ++i) {
        int32_t stat = 12 + (cls ? cls->stat_reqs[i] / 4 : 0);
        sheet->stats[i] = stat < min_stat ? min_stat : stat;
    }
    for (int i = 0; i < RVN_SKILL_COUNT; ++i)
        sheet->skills[i] = cls && cls->skill_mods[i] > 0 ? cls->skill_mods[i] : 0;
}

void rvn_char_sheet_tick(struct rvn_char_sheet *sheet, struct rvn_combatant *c_opt)
{
    if (!sheet) return;
    if (sheet->spell_cooldown > 0) --sheet->spell_cooldown;
    if (sheet->poison_ticks > 0) {
        --sheet->poison_ticks;
        if (c_opt && c_opt->hp > 0 && (sheet->poison_ticks % 6) == 0) {
            c_opt->hp -= 1;
            if (c_opt->hp == 0) {
                c_opt->state = RVN_COMBAT_DEAD;
                spell_copy(c_opt->anim_state, sizeof(c_opt->anim_state), "death");
            }
        }
    }
}

static int32_t spell_scaled_pool(int64_t base, int64_t pct, int32_t min_pct, int32_t min_pool)
{
    if (base <= 0) return min_pool;
    if (pct < min_pct) pct = min_pct;
    if (base > (int64_t)INT32_MAX * 100 / pct) return INT32_MAX;
    return spell_clamp(base * pct / 100, min_pool, INT32_MAX);
}

void rvn_char_sheet_apply_to_combatant(const struct rvn_char_sheet *sheet,
                                      const struct rvn_prog_rules *pr,
                                      const struct rvn_combat_rules *cr,
                                      struct rvn_combatant *c)
{
    if (!sheet || !c) return;
    c->level = sheet->level;
    int64_t base_hp = (int64_t)sheet->level * (cr ? cr->health_per_level : 25);
    int64_t base_stm = (int64_t)sheet->level * (cr ? cr->fatigue_per_level : 75);
    int64_t base_mp = (int64_t)sheet->level * (cr ? cr->mana_per_level : 25);

    const struct rvn_class_rules *cls = rvn_prog_find_class(pr, sheet->class_name);
    int32_t mods[RVN_STAT_COUNT];
    for (int i = 0; i < RVN_STAT_COUNT; ++i)
        mods[i] = rvn_prog_stat_mod(pr, i, sheet->stats[i]);

    c->max_hp = spell_scaled_pool(base_hp, 100 + (int64_t)mods[1] +
                                  (cls ? cls->health_mod : 0), 20, 1);
    c->max_stamina = spell_scaled_pool(base_stm, 100 + (int64_t)(cls ? cls->fatigue_mod : 0),
                                       20, 1);
    c->max_mana = spell_scaled_pool(base_mp, 100 + (int64_t)mods[5] +
                                    (cls ? cls->mana_mod : 0), 10, 0);
    if (c->hp > c->max_hp) c->hp = c->max_hp;
    if (c->stamina > c->max_stamina) c->stamina = c->max_stamina;
    if (c->mana > c->max_mana) c->mana = c->max_mana;

    c->attack_mod = spell_clamp((int64_t)mods[2] + mods[4] + sheet->skills[0],
                                INT32_MIN, INT32_MAX);
    c->defense_mod = spell_clamp((int64_t)mods[3] + mods[4] + sheet->skills[1],
                                 INT32_MIN, INT32_MAX);
    c->strength_mod = mods[0];
}

int rvn_char_sheet_add_xp(struct rvn_char_sheet *sheet, int32_t xp_gain)
{
    if (!sheet || xp_gain < 0) return -1;
    sheet->xp = spell_clamp((int64_t)sheet->xp + xp_gain, INT32_MIN, INT32_MAX);
    int leveled = 0;
    while (sheet->level < RVN_MAX_STAT_LEVEL && sheet->xp >= sheet->next_level_xp) {
        ++sheet->level;
        sheet->stat_points = spell_clamp((int64_t)sheet->stat_points + 2, INT32_MIN, INT32_MAX);
        sheet->skill_points = spell_clamp((int64_t)sheet->skill_points + 5, INT32_MIN, INT32_MAX);
        sheet->next_level_xp = spell_clamp((int64_t)sheet->next_level_xp +
                                           (int64_t)sheet->level * 1000,
                                           INT32_MIN, INT32_MAX);
        leveled = 1;
    }
    return leveled;
}

int rvn_char_sheet_spend_stat(struct rvn_char_sheet *sheet, int stat_idx, int32_t delta)
{
    if (!sheet || stat_idx < 0 || stat_idx >= RVN_STAT_COUNT || delta <= 0 ||
        delta > sheet->stat_points || (int64_t)sheet->stats[stat_idx] + delta > RVN_MAX_STAT_LEVEL)
        return -1;
    sheet->stats[stat_idx] += delta;
    sheet->stat_points -= delta;
    return 0;
}

int rvn_char_sheet_spend_skill(struct rvn_char_sheet *sheet, int skill_idx, int32_t delta)
{
    if (!sheet || skill_idx < 0 || skill_idx >= RVN_SKILL_COUNT || delta <= 0 ||
        delta > sheet->skill_points || (int64_t)sheet->skills[skill_idx] + delta > INT32_MAX)
        return -1;
    sheet->skills[skill_idx] += delta;
    sheet->skill_points -= delta;
    return 0;
}

int rvn_spell_cast(struct rvn_combatant *caster, struct rvn_char_sheet *sheet,
                   struct rvn_combatant *target, struct rvn_char_sheet *target_sheet,
                   const struct rvn_spell_catalog *cat,
                   uint32_t variant_idx, const struct rvn_char_catalog *chars,
                   struct rvn_rng *rng, int32_t *out_damage)
{
    if (!caster || !target || !cat || !cat->variants || variant_idx >= cat->variant_count ||
        caster->hp <= 0 || caster->state == RVN_COMBAT_DEAD || caster->paralyze_ticks > 0)
        return -1;
    const struct rvn_spell_variant *v = &cat->variants[variant_idx];
    if (!cat->spells || v->spell_idx < 0 || (uint32_t)v->spell_idx >= cat->spell_count ||
        (sheet && (sheet->spell_cooldown || sheet->skills[2] < v->req_skill)) ||
        v->mana_cost < 0 || caster->mana < v->mana_cost)
        return -1;

    const struct rvn_spell_def *sp = &cat->spells[v->spell_idx];
    #define MATCH(label) (spell_eq(v->name, (label)) || spell_eq(sp->name, (label)))
    int revive = MATCH("Restore Life") || MATCH("Revive");
    int healing = revive || MATCH("Heal") || MATCH("Advanced healing") ||
                  MATCH("Priest Heal") || MATCH("HighPriest Heal") || MATCH("Nourish");
    int cure = MATCH("CureP") || MATCH("Cure Poison");
    int life_drain = MATCH("Blood Drain") || MATCH("Vampiric Drain");
    int mana_drain = MATCH("Mana Drain") || MATCH("Priest Mana Drain") ||
                     MATCH("Essence Drain") || MATCH("YMana Drain") || MATCH("YManaDrain");
    if ((healing || cure) && !revive &&
        (target->hp <= 0 || target->state == RVN_COMBAT_DEAD))
        return -1;
    caster->mana -= v->mana_cost;
    if (sheet) sheet->spell_cooldown = v->wait_ticks > 0 ? (uint32_t)v->wait_ticks : 10u;
    spell_copy(caster->anim_state, sizeof(caster->anim_state),
               *sp->anim_name ? sp->anim_name : "invoke1");

    if (MATCH("Invisible") || MATCH("Invisibility") || MATCH("Priest Invisibility")) {
        target->invis_ticks = 300u;
        if (out_damage) *out_damage = 0;
        return 0;
    }
    if (MATCH("Shield") || MATCH("Magic Shield") || MATCH("Protection") ||
        MATCH("Iron Skin") || MATCH("Aura")) {
        target->shield_ticks = 450u;
        if (out_damage) *out_damage = 0;
        return 0;
    }
    if (MATCH("Light") || MATCH("Illumination") || MATCH("Globe of Light")) {
        target->light_ticks = 900u;
        if (out_damage) *out_damage = 0;
        return 0;
    }
    #undef MATCH

    int64_t damage = v->min_dmg;
    if (rng && v->max_dmg > v->min_dmg) {
        uint64_t span = (uint64_t)((int64_t)v->max_dmg - v->min_dmg + 1);
        damage += span > UINT32_MAX ? (int64_t)(uint32_t)(rvn_rng_next(rng) >> 32)
                                   : (int64_t)rvn_rng_below(rng, (uint32_t)span);
    }
    int32_t dmg = spell_clamp(damage, 0, INT32_MAX);
    if (healing || cure) {
        if (cure && target_sheet) target_sheet->poison_ticks = 0;
        target->hp = spell_clamp((int64_t)target->hp + dmg, 0,
                                 target->max_hp > 0 ? target->max_hp : INT32_MAX);
        if (revive && target->state == RVN_COMBAT_DEAD && target->hp > 0) {
            target->state = RVN_COMBAT_IDLE;
            spell_copy(target->anim_state, sizeof(target->anim_state), "stand");
        }
        if (out_damage) *out_damage = cure ? 0 : dmg;
        return 0;
    }
    #define ICE_NAME(name) (spell_name_eq((name), "ice arrow") || \
                            spell_name_eq((name), "icebolt") || \
                            spell_name_eq((name), "ice storm") || \
                            spell_name_eq((name), "priest ice bolt") || \
                            spell_name_eq((name), "priest ice storm"))
    int is_ice = sp->damage_type == RVN_DT_FREEZE || ICE_NAME(sp->name) || ICE_NAME(v->name);
    int is_paralyze = spell_contains(sp->name, "paralyze") || spell_contains(v->name, "paralyze") ||
                      spell_contains(sp->name, "stun") || spell_contains(v->name, "stun");
    #undef ICE_NAME
    const struct rvn_char_def *def_char = rvn_char_catalog_find(chars, target->name);
    caster->invis_ticks = 0u;
    if (target->boss_flags & RVN_CF_INVULNERABLE) {
        if (is_ice && !(target->boss_flags & RVN_CF_MAGIC_IMMUNE) &&
            (target->boss_flags & RVN_CF_FLYING) && target->iced_ticks < 72u)
            target->iced_ticks = 72u;
        if (is_paralyze && !(target->boss_flags & RVN_CF_MAGIC_IMMUNE) &&
            !(def_char && def_char->no_paralyze) && target->paralyze_ticks < 90u)
            target->paralyze_ticks = 90u;
        if (out_damage) *out_damage = 0;
        return 0;
    }
    if (def_char && sp->damage_type >= 0 && sp->damage_type < 10) {
        int32_t resistance = def_char->damage_mods[sp->damage_type];
        damage = resistance >= 100 ? 0 : damage * (100 - (int64_t)resistance) / 100;
    }
    int is_magic_dt = (sp->damage_type == RVN_DT_MAGICAL ||
                       sp->damage_type == RVN_DT_BURN ||
                       sp->damage_type == RVN_DT_FREEZE ||
                       sp->damage_type == RVN_DT_POISON);
    if ((target->boss_flags & RVN_CF_MAGIC_IMMUNE) && is_magic_dt) {
        damage = 0;
    } else {
        if ((target->boss_flags & RVN_CF_HALFDAMAGE_MAGIC) && is_magic_dt) damage /= 2;
        if ((target->boss_flags & RVN_CF_HALFDAMAGE_PHYS) && !is_magic_dt) damage /= 2;
        if ((target->boss_flags & RVN_CF_ARMORED) && sp->damage_type != RVN_DT_FREEZE)
            damage /= 7;
        if (is_magic_dt && damage > 0 && target->shield_ticks > 0) {
            damage -= 15;
            if (damage < 1) damage = 1;
        }
    }
    if (!(target->boss_flags & RVN_CF_MAGIC_IMMUNE) && is_ice && target->iced_ticks < 72u)
        target->iced_ticks = 72u;
    if (!(target->boss_flags & RVN_CF_MAGIC_IMMUNE) && is_paralyze &&
        !(def_char && def_char->no_paralyze) && target->paralyze_ticks < 90u)
        target->paralyze_ticks = 90u;
    dmg = spell_clamp(damage, 0, INT32_MAX);
    int32_t old_hp = target->hp;
    int no_die = (target->boss_flags & RVN_CF_NODIE) && (int64_t)target->hp - dmg < 1;
    if (no_die) {
        if (target->hp > 1) target->hp = 1;
    } else {
        target->hp = spell_clamp((int64_t)target->hp - dmg, 0, INT32_MAX);
    }
    int32_t dealt = old_hp > target->hp ? old_hp - target->hp : 0;
    if (life_drain)
        caster->hp = spell_clamp((int64_t)caster->hp + dealt / 2, 0,
                                 caster->max_hp > 0 ? caster->max_hp : INT32_MAX);
    if (mana_drain)
        caster->mana = spell_clamp((int64_t)caster->mana + dealt / 2, 0,
                                   caster->max_mana > 0 ? caster->max_mana : INT32_MAX);
    if (!target->hp && !no_die) {
        target->state = RVN_COMBAT_DEAD;
        spell_copy(target->anim_state, sizeof(target->anim_state), "death");
    } else if (target_sheet && sp->poison_chance > 0 &&
               !(target->boss_flags & RVN_CF_MAGIC_IMMUNE)) {
        uint32_t roll = rng ? rvn_rng_below(rng, 100) : 0;
        int32_t resistance = def_char ? def_char->damage_mods[RVN_DT_POISON] : 0;
        if (roll < (uint32_t)sp->poison_chance && resistance < 100) {
            int32_t dur = v->loop_ticks > 0 ? v->loop_ticks : 60;
            target_sheet->poison_ticks =
                spell_clamp((int64_t)target_sheet->poison_ticks + dur, 0, INT32_MAX);
        }
    }
    if (out_damage) *out_damage = dmg;
    return 0;
}

void rvn_char_sheet_hash(const struct rvn_char_sheet *sheet, struct rvn_hash *hs)
{
    if (!sheet || !hs) return;
    rvn_hash_bytes(hs, sheet->class_name, sizeof(sheet->class_name));
    rvn_hash_u32(hs, (uint32_t)sheet->level);
    rvn_hash_u32(hs, (uint32_t)sheet->xp);
    rvn_hash_u32(hs, (uint32_t)sheet->next_level_xp);
    rvn_hash_u32(hs, (uint32_t)sheet->stat_points);
    rvn_hash_u32(hs, (uint32_t)sheet->skill_points);
    for (int i = 0; i < RVN_STAT_COUNT; ++i)
        rvn_hash_u32(hs, (uint32_t)sheet->stats[i]);
    for (int i = 0; i < RVN_SKILL_COUNT; ++i)
        rvn_hash_u32(hs, (uint32_t)sheet->skills[i]);
    rvn_hash_u32(hs, sheet->spell_cooldown);
    rvn_hash_u32(hs, (uint32_t)sheet->poison_ticks);
}

uint64_t rvn_char_sheet_digest(const struct rvn_char_sheet *sheet)
{
    if (!sheet) return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_char_sheet_hash(sheet, &hash);
    return rvn_hash_digest(&hash);
}
