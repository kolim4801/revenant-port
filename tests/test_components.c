/* SPDX-License-Identifier: GPL-3.0-or-later */
/* L0-1 component gate: every src/ module of the MASTER-PLAN §6 table is
 * built, linked into one binary and answers with its identity — the exe
 * wiring is covered by running the binary itself. Plain C11, no framework:
 * CHECK returns nonzero on first failure (NDEBUG-safe, unlike assert()). */
#include <stdio.h>
#include <string.h>

#include "ai/ai.h"
#include "audio/audio.h"
#include "core/core.h"
#include "core/version.h"
#include "editor/editor.h"
#include "fmt/fmt.h"
#include "input/input.h"
#include "platform/platform.h"
#include "render/render.h"
#include "sim/sim.h"
#include "ui/ui.h"
#include "vfs/vfs.h"

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      return 1;                                                        \
    }                                                                  \
  } while (0)

int main(void)
{
  static const struct {
    const char *name;
    const char *(*component)(void);
  } mods[] = {
    { "core", rvn_core_component },      { "platform", rvn_platform_component },
    { "render", rvn_render_component },  { "fmt", rvn_fmt_component },
    { "sim", rvn_sim_component },        { "ai", rvn_ai_component },
    { "ui", rvn_ui_component },          { "input", rvn_input_component },
    { "vfs", rvn_vfs_component },        { "audio", rvn_audio_component },
    { "editor", rvn_editor_component },
  };

  /* version shape (single source of truth: src/core/version.h) */
  CHECK(strcmp(RVN_VERSION_STR, "0.2.0") == 0);

  for (size_t i = 0; i < sizeof mods / sizeof mods[0]; i++) {
    const char *id = mods[i].component();
    if (strcmp(id, mods[i].name) != 0) {
      fprintf(stderr, "FAIL: module '%s' answers '%s'\n", mods[i].name, id);
      return 1;
    }
  }

  puts("components: 11/11 ok");
  return 0;
}
