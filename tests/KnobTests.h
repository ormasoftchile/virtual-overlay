#pragma once

// LCTECH rotary knob test suite.
//
// Covers the protocol encoder (payload layout, native output reports, the
// physically validated default bindings, shortcut parsing and device
// validation) and the KnobProvisioner lifecycle against a fake HID transport
// (startup scan, arrival/removal, enable/disable, retries, cancellation,
// reapply/restore), plus knob settings persistence.
//
// Implemented in KnobTests.cpp and invoked by the runner in
// PresenterTests.cpp for both the dedicated `--knob-only` run and the full
// suite. Returns the number of failures this suite added (the runner adds it
// to its own tally) and updates the shared pass/fail counters g_passed /
// g_failed defined in PresenterTests.cpp.
int RunKnobTests();
