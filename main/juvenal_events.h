#pragma once

struct JuvenalEventState {
    const char *phase;
    bool can_connect;
};

void juvenal_events_init(JuvenalEventState (*state)(), bool (*reserve)(), void (*activate)(), void (*release)());
void juvenal_events_start_if_enabled();
void juvenal_events_yield_to_audio();
const char *juvenal_events_status();
const char *juvenal_events_last_result();
