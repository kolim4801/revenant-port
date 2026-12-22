/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_ENDLESS_INTERNAL_H
#define RVN_SIM_ENDLESS_INTERNAL_H

#include "sim/endless.h"

enum rvn_endless_err rvn_endless_hc_commit_tx(const char *save_root,
    struct rvn_endless_session *s_opt, struct rvn_endless_char *victim,
    struct rvn_endless_char *recipients, size_t recipient_count,
    const struct rvn_endless_fallen_entry *entry);

enum rvn_endless_err rvn_endless_fallen_read_all(const char *save_root,
    struct rvn_endless_fallen_entry **out_entries, size_t *out_count);

#endif /* RVN_SIM_ENDLESS_INTERNAL_H */
