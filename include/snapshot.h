// systop — snapshot decoding and collector client.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "cpu.h"
#include "gpu.h"
#include "memory.h"
#include "network.h"
#include "power.h"
#include <string>
#include <vector>

// The decoded contents of one collector snapshot.
//
// Deliberately the same shapes the collectors produce, so the renderer draws
// from an identical structure whether the data arrived over the socket or was
// read directly.
struct Snapshot {
    int64_t timestamp = 0;
    std::vector<GpuStats> gpus;
    CpuSummary cpu;
    std::vector<CoreStats> cores;
    int core_count = 0;
    int thread_count = 0;
    MemStats memory;
    std::vector<IfaceStats> network;
    PowerStats power;
};

// Decode a snapshot document.
//
// The input arrives from another process, so this is written to reject rather
// than to trust: nesting and length are bounded, numbers are range checked, and
// any structural error fails the whole parse instead of yielding a
// half-populated result. Returns false and sets `error` on malformed input.
bool snapshot_parse(const std::string& text, Snapshot& out, std::string& error);

// Connects to the collector socket and reads one snapshot.
//
// Write-only from the peer's perspective: this sends nothing, it only reads
// until the collector closes the connection.
class SnapshotClient {
public:
    bool fetch(const std::string& socket_path, Snapshot& out, std::string& error);

private:
    std::string buffer_;
};
