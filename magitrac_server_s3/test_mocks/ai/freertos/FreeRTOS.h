#pragma once
// Host stub for test_claude_ai.cpp only: the AI "task" runs synchronously
// inside its create call, so a test sees the finished request as soon as
// aiBegin() returns.  The real task parks itself (vTaskSuspend, never
// returning); here that throws out to the create call.
#include <stdint.h>
typedef void*    SemaphoreHandle_t;
typedef void*    TaskHandle_t;
typedef int      BaseType_t;
#define pdPASS 1
#define portMAX_DELAY 0xFFFFFFFFu
enum eTaskState { eRunning, eReady, eBlocked, eSuspended, eDeleted };
struct MockTaskParked {};
static inline BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void*), const char*, uint32_t,
                                                         void* arg, int, TaskHandle_t* h, int, uint32_t) {
    if (h) *h = (TaskHandle_t)1;
    try { fn(arg); } catch (const MockTaskParked&) {}
    return pdPASS;
}
static inline void       vTaskSuspend(TaskHandle_t) { throw MockTaskParked(); }
static inline void       vTaskDelay(uint32_t) {}
static inline eTaskState eTaskGetState(TaskHandle_t) { return eSuspended; }
static inline void       vTaskDeleteWithCaps(TaskHandle_t) {}
