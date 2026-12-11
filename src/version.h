// SPDX-License-Identifier: MIT
// DualMesh – firmware version and project information (shown on the "About" page in Settings > System).
// Bump DM_FW_VERSION for every release (semantic version). DM_GIT_REV is set by
// tools/git_rev.py at build time (short commit hash, "+" = uncommitted changes).
#pragma once

#define DM_FW_VERSION "0.1.12"
#ifndef DM_GIT_REV
#define DM_GIT_REV "unknown"
#endif
#define DM_AUTHOR "GeekGarage.dk"
#define DM_PROJECT_URL "https://github.com/geekgarage/dualmesh"
#define DM_PROJECT_URL_SHORT "github.com/geekgarage/dualmesh"
#define DM_LICENSE "MIT"
// The bug report page (docs/rapport/ via GitHub Pages).
#define DM_REPORT_URL "https://geekgarage.github.io/dualmesh/rapport/"
#define DM_REPORT_URL_SHORT "geekgarage.github.io/dualmesh/rapport"
