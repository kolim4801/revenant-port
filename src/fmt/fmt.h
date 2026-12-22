/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fmt: Bounded archive/resource/level/script/save readers and validated writers from clean-room notes (MASTER-PLAN §6). */
#ifndef RVN_FMT_H
#define RVN_FMT_H
#include "fmt/cgsr.h"
#include "fmt/def.h"
#include "fmt/map.h"
#include "fmt/media.h"
#include "fmt/save.h"

/* Component identity — one per src/ module (family convention swat3-port L0-1). */
const char *rvn_fmt_component(void);

#endif /* RVN_FMT_H */
