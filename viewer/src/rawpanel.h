#pragma once
// The "Raw API" panel: everything the recording holds at this moment, as recorded and unrounded by the viewer's own
// reading of it. Values the recording does not hold are shown as "-", never filled in.

#include "replay.h"

struct ImFont;

namespace erv {

void RawPanel(const Part& part, double t, int& focus, bool* open, float scale, ImFont* mono);

}  // namespace erv
