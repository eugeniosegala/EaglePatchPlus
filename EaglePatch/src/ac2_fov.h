#pragma once

#include <windows.h>
#include <stdint.h>

namespace ac2_fov
{
bool Install(HMODULE gameModule, float fovMultiplier, bool lockFov = false);
void LogSummary();

namespace detail
{
// Exposed to the regression test, which executes the production trampolines.
extern uintptr_t continuation;
extern uintptr_t commitContinuation;
extern uintptr_t activateContinuation;
extern uintptr_t worldPointer;
extern uintptr_t switchingCamera;
extern uintptr_t chainCount;
extern float multiplier;
extern bool locked;
extern volatile uint32_t changes;
extern volatile uint32_t linkedChanges;
extern volatile uint32_t activations;
extern float originalFov;
extern float scaledFov;

// Returns false when the requested angle must be kept unchanged.
bool ComputeFov(uint32_t requestedBits, bool lockFov, float fovMultiplier, uint32_t* resultBits);
uint32_t __cdecl AdjustFov(const void* camera, uint32_t requestedBits);
void __cdecl ActivateCamera(const uintptr_t* handle);
void Hook();
void CommitHook();
void ActivateHook();
}
}
