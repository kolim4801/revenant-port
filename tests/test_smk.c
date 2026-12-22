/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fmt/smk.h"
#include "core/core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static void write_u32_le(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)v;
    dst[1] = (uint8_t)(v >> 8);
    dst[2] = (uint8_t)(v >> 16);
    dst[3] = (uint8_t)(v >> 24);
}

static void synthetic_gate(void)
{
    uint8_t buf[155] = {0};
    const uint8_t pal0[8] = {2, 63, 0, 32, 0xFF, 0xFE, 0, 0};
    const uint8_t pal1[8] = {2, 0, 63, 0, 0xFF, 0xFE, 0, 0};
    const uint8_t pcm_in[16] = {
        0x10, 0x01, 0x20, 0x02, 0x30, 0x03, 0x40, 0x04,
        0x50, 0x05, 0x60, 0x06, 0x70, 0x07, 0x80, 0x08
    };
    const uint8_t vid0[4] = {0, 0, 0, 0};
    const uint8_t pixel0[4] = {255, 0, 130, 255};
    const uint8_t pixel1[4] = {0, 255, 0, 255};
    uint8_t rgba[8 * 16 * 4];
    struct rvn_smk *s = NULL;
    struct rvn_smk_info info;
    struct rvn_smk_audio_info ai;
    size_t alen;

    memcpy(buf, "SMK2", 4);
    write_u32_le(buf + 4, 8);
    write_u32_le(buf + 8, 8);
    write_u32_le(buf + 12, 2);
    write_u32_le(buf + 16, (uint32_t)-100000);
    write_u32_le(buf + 20, 2);
    write_u32_le(buf + 0x18, 16);
    write_u32_le(buf + 0x34, 1);
    write_u32_le(buf + 0x48, 0x60005622u);

    write_u32_le(buf + 104, 32);
    write_u32_le(buf + 108, 8);
    buf[112] = 0x03;
    buf[113] = 0x01;
    buf[114] = 0x00;

    memcpy(buf + 115, pal0, sizeof pal0);
    write_u32_le(buf + 123, 20u);
    memcpy(buf + 127, pcm_in, sizeof pcm_in);
    memcpy(buf + 143, vid0, sizeof vid0);
    memcpy(buf + 147, pal1, sizeof pal1);

    CHECK(rvn_smk_open_mem(buf, sizeof buf, &s) == RVN_SMK_OK);
    rvn_smk_get_info(s, &info);
    CHECK(info.version == 2 && info.width == 8 && info.height == 8);
    CHECK(info.frames == 2 && info.flags == 2 && info.audio_track_count == 1);
    CHECK(rvn_smk_get_audio_info(s, 0, &ai) == 1);
    CHECK(ai.present == 1 && ai.sample_rate == 22050);
    CHECK(ai.channels == 1 && ai.bits == 16 && ai.compressed == 0);
    CHECK(rvn_smk_get_audio_info(s, 1, &ai) == 0);

    CHECK(rvn_smk_next_frame(s) == RVN_SMK_OK);
    CHECK(rvn_smk_frame_index(s) == 1);
    const uint8_t *pcm = rvn_smk_audio_bytes(s, 0, &alen);
    CHECK(pcm != NULL && alen == sizeof pcm_in);
    CHECK(memcmp(pcm, pcm_in, sizeof pcm_in) == 0);
    CHECK(rvn_smk_copy_rgba(s, rgba, 8, 8) == RVN_SMK_OK);
    CHECK(memcmp(rgba, pixel0, sizeof pixel0) == 0);
    CHECK(rvn_smk_copy_rgba(s, rgba, 8, 16) == RVN_SMK_OK);
    CHECK(memcmp(rgba, rgba + 32, 32) == 0);
    CHECK(rvn_smk_copy_rgba(s, rgba, 8, 9) == RVN_SMK_ERR_ARG);
    const uint64_t d0 = rvn_smk_frame_digest(s);

    CHECK(rvn_smk_next_frame(s) == RVN_SMK_OK);
    CHECK(rvn_smk_frame_index(s) == 2);
    CHECK(rvn_smk_audio_bytes(s, 0, &alen) == NULL && alen == 0);
    CHECK(rvn_smk_copy_rgba(s, rgba, 8, 8) == RVN_SMK_OK);
    CHECK(memcmp(rgba, pixel1, sizeof pixel1) == 0);
    const uint64_t d1 = rvn_smk_frame_digest(s);
    CHECK(d1 != d0);

    CHECK(rvn_smk_next_frame(s) == RVN_SMK_ERR_EOF);
    CHECK(rvn_smk_rewind(s) == RVN_SMK_OK);
    CHECK(rvn_smk_frame_index(s) == 0);
    CHECK(rvn_smk_next_frame(s) == RVN_SMK_OK);
    CHECK(rvn_smk_frame_digest(s) == d0);
    CHECK(rvn_smk_next_frame(s) == RVN_SMK_OK);
    CHECK(rvn_smk_frame_digest(s) == d1);
    rvn_smk_close(&s);
    CHECK(s == NULL);

    CHECK(rvn_smk_open_mem(NULL, sizeof buf, &s) == RVN_SMK_ERR_ARG);
    CHECK(rvn_smk_open_mem(buf, sizeof buf, NULL) == RVN_SMK_ERR_ARG);
    CHECK(rvn_smk_open_mem(buf, 50, &s) == RVN_SMK_ERR_FORMAT);
    memcpy(buf, "BAD!", 4);
    CHECK(rvn_smk_open_mem(buf, sizeof buf, &s) == RVN_SMK_ERR_FORMAT);
}

static void owner_gate(const char *root)
{
    static const char *const movies[] = {
        "Disk2/MIX_FMV1.SMK",
        "Disk2/MIX_FMV2.SMK",
        "Disk2/Mix_fmv3english.smk",
        "Disk2/MIX_CREDITS.SMK"
    };

    for (size_t i = 0; i < sizeof movies / sizeof movies[0]; ++i) {
        char path[4096];
        int len = snprintf(path, sizeof path, "%s/%s", root, movies[i]);
        CHECK(len >= 0 && (size_t)len < sizeof path);

        struct rvn_smk *s = NULL;
        struct rvn_smk_info info;
        struct rvn_smk_audio_info ai;
        enum rvn_smk_err rc = rvn_smk_open_file(path, &s);
        CHECK(rc == RVN_SMK_OK);
        rvn_smk_get_info(s, &info);
        CHECK(info.version == 2);
        CHECK(info.width == 640);
        CHECK(info.frames > 1000);
        CHECK(rvn_smk_get_audio_info(s, 0, &ai) == 1);
        CHECK(ai.sample_rate == 44100);
        CHECK(ai.channels == 2);
        CHECK(ai.bits == 16);
        CHECK(ai.compressed == 1);

        size_t pixels = (size_t)info.width * (info.height * 2u);
        uint8_t *rgba = malloc(pixels * 4u);
        CHECK(rgba != NULL);

        size_t total_audio_bytes = 0;
        int64_t pcm_energy = 0;
        size_t nonzero_rgb = 0;
        for (unsigned f = 0; f < 20; ++f) {
            rc = rvn_smk_next_frame(s);
            if (rc != RVN_SMK_OK) {
                fprintf(stderr, "smk fail %s frame=%u rc=%d (%s)\n",
                        movies[i], f, (int)rc, rvn_smk_strerror(rc));
            }
            CHECK(rc == RVN_SMK_OK);

            size_t alen;
            const uint8_t *pcm = rvn_smk_audio_bytes(s, 0, &alen);
            total_audio_bytes += alen;
            for (size_t j = 0; j < alen / 2u; ++j) {
                uint16_t le = (uint16_t)(pcm[2u * j] |
                                         ((uint16_t)pcm[2u * j + 1u] << 8));
                int64_t sample = (int16_t)le;
                pcm_energy += sample < 0 ? -sample : sample;
            }

            CHECK(rvn_smk_copy_rgba(s, rgba, info.width, info.height * 2u) == RVN_SMK_OK);
            for (size_t j = 0; j < pixels * 4u; j += 4u) {
                if ((rgba[j] | rgba[j + 1u] | rgba[j + 2u]) != 0)
                    ++nonzero_rgb;
            }
        }
        const uint64_t d19 = rvn_smk_frame_digest(s);
        CHECK(total_audio_bytes > 0);
        CHECK(pcm_energy > 0);
        CHECK(nonzero_rgb > 0);

        CHECK(rvn_smk_rewind(s) == RVN_SMK_OK);
        for (unsigned f = 0; f < 20; ++f)
            CHECK(rvn_smk_next_frame(s) == RVN_SMK_OK);
        CHECK(rvn_smk_frame_digest(s) == d19);

        free(rgba);
        rvn_smk_close(&s);
    }
}

int main(int argc, char **argv)
{
    const char *root = argc > 1 && argv[1][0] ? argv[1] : getenv("RVN_OWNER_DIR");
    synthetic_gate();
    if (root && root[0])
        owner_gate(root);
    return EXIT_SUCCESS;
}
