#pragma once

#include "SqlSettings.h"
#include <functional>
#include <string_view>

// Only linked by the isolated rebuild fixture.
namespace SqlRebuild
{
enum class Phase { Idle, Queued, Preparing, Copying, Replacing, Committing, Finished };
struct Status
{
    std::string id;
    Phase phase{};
    unsigned rows = 0, bytes = 0, instructions = 0, peakSliceUs = 0, commitUs = 0, cacheBytes = 0;
    std::string outcome;
};
enum class Admission { Accepted, Busy, Duplicate };
enum class Cancellation { Requested, TooLate, Unknown };
Admission queue(const std::string &id);
Cancellation cancel(std::string_view id);
Status status();
void finish(const SqlOutcome &out);
extern thread_local std::string_view reserved;
using Yield = std::function<void()>;
void run(const SqlSettings &settings, const SqlChange &job, SqlOutcome &out, const Yield &yield);
}
