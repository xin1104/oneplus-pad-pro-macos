// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Pair every true request (including a timeout) with false on resume/abort.
// Call only from a sleepable thread, outside the DP and audio queue locks.
extern "C" bool opd2404_audio_system_sleep(bool sleep);
extern "C" bool opd2404_audio_dp_quiesce(bool hold);
