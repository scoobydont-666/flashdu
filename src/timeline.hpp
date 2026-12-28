// SPDX-License-Identifier: MIT
#pragma once
#include "common.hpp"

// Writer hooks. Call before_rebuild and record in the same transaction as
// modifications to nodes. pulse may run outside that transaction.
void timeline_schema(DB&);
void timeline_before_rebuild(DB&);
void timeline_record(DB&, bool rebuilt);
void timeline_pulse(DB&);

int timeline(DB&, const Options&);
std::string timeline_forecast_json(DB&, int64_t since_ms);
