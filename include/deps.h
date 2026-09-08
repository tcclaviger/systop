// systop — optional runtime dependency reporting.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "config.h"

// Reports which optional runtime facilities are present and, for each one that
// is missing, the exact command that would provide it. Probed at runtime so it
// can see facts an installer cannot, such as whether the RAPL counter is
// actually readable by this user.
//
// Returns true when everything required for full functionality is available.
bool deps_report(const Config& cfg, bool daemon);
