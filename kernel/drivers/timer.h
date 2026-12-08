#pragma once
#include <stdint.h>
#include "../idt/idt.h"
#include "../multitasking/task.h"

static volatile uint64_t tick_count    = 0;
static volatile uint32_t channel_0_hz  = 100;

#define NANOSEC(t) ((t * 1000) / channel_0_hz) * 1000000ULL 

#define NANOSEC_TO_TICKS(ns) \
    (((uint64_t)(ns) * (uint64_t)(channel_0_hz)) / 1000000000ULL)

#define MILLISEC_TO_TICKS(ms) \
    (((uint64_t)(ms) * (uint64_t)(channel_0_hz)) / 1000ULL)

#define TICKS_TO_MILLISEC(ticks) \
    (((uint64_t)(ticks) * 1000ULL) / (uint64_t)(channel_0_hz))

void timer_handler(system_state *sys);
void timer_wait_t(uint32_t ticks);
void init_timer(void);
void timer_config(uint32_t hz);

uint64_t get_tick_count(void);
uint64_t get_uptime_ns(void);
uint64_t get_uptime_ms(void);
uint64_t get_uptime_seconds(void);
uint64_t get_ns_per_tick(void);