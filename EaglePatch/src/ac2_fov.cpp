#include "ac2_fov.h"
#include "ac2_image.h"

#include <string.h>

#include "patcher.h"
#include "../shared/logger.h"

namespace ac2_fov
{
namespace detail
{
uintptr_t continuation = 0;
uintptr_t commitContinuation = 0;
uintptr_t activateContinuation = 0;
uintptr_t worldPointer = 0;
uintptr_t switchingCamera = 0;
uintptr_t chainCount = 0;
float multiplier = 1.0f;
bool locked = false;
volatile uint32_t changes = 0;
volatile uint32_t linkedChanges = 0;
volatile uint32_t activations = 0;
float originalFov = 0.0f;
float scaledFov = 0.0f;
// Measured active-camera input during normal gameplay on the verified Steam build.
static const float gameplayFov = 0.768f;
static const float minFov = 0.05f;
static const float maxFov = 1.5f;
// Address constants, so the trampolines can call these before any C++ initialisation.
static uint32_t(__cdecl* adjustEntry)(const void*, uint32_t) = &AdjustFov;
static void(__cdecl* activateEntry)(const uintptr_t*) = &ActivateCamera;
static volatile LONG linkedLogged = 0;
static volatile LONG activationLogged = 0;

bool ComputeFov(uint32_t requestedBits, bool lockFov, float fovMultiplier, uint32_t* resultBits)
{
	// Test the bits: the plugin builds with /fp:fast, where NaN comparisons are
	// unreliable. Zero, negative and non-finite camera inputs stay untouched.
	if (static_cast<int32_t>(requestedBits) <= 0 || requestedBits >= 0x7F800000u)
		return false;
	float value = 0.0f;
	memcpy(&value, &requestedBits, sizeof(value));
	if (lockFov)
		value = gameplayFov; // Scripted zooms may cross the dynamic range below.
	else if (value < minFov || value > maxFov)
		return false;
	value *= fovMultiplier;
	if (value < minFov)
		value = minFov;
	else if (value > maxFov)
		value = maxFov;
	memcpy(resultBits, &value, sizeof(value));
	return true;
}

enum CameraRole { OtherCamera, ActiveCamera, LinkedCamera };

// The rendered view comes from the active camera, but during a camera
// transition the active camera is a blend that copies or interpolates the
// committed FOV of the cameras it blends. Those cameras, and a camera being
// switched in, must carry the adjusted FOV too, or the stock angle reaches the
// screen until the transition ends. The engine's own chain walk decides blend
// membership; reflection, shadow and other cameras stay untouched.
static CameraRole RoleOf(const void* camera)
{
	const uintptr_t address = reinterpret_cast<uintptr_t>(camera);
	if (switchingCamera && *reinterpret_cast<const uintptr_t*>(switchingCamera) == address)
		return LinkedCamera;
	const uintptr_t world = worldPointer ? *reinterpret_cast<const uintptr_t*>(worldPointer) : 0;
	if (!world)
		return OtherCamera;
	const uintptr_t* handle = *reinterpret_cast<const uintptr_t* const*>(world + 0x34);
	if (!handle || !(handle[2] & 0x80000000u) || !handle[0])
		return OtherCamera;
	if (handle[0] == address)
		return ActiveCamera;
	typedef int(__cdecl * ChainCount)(const void*);
	return chainCount && reinterpret_cast<ChainCount>(chainCount)(camera) != 0 ? LinkedCamera : OtherCamera;
}

uint32_t __cdecl AdjustFov(const void* camera, uint32_t requestedBits)
{
	uint32_t resultBits = requestedBits;
	const CameraRole role = RoleOf(camera);
	if (role == OtherCamera || !ComputeFov(requestedBits, locked, multiplier, &resultBits))
		return requestedBits;
	if (changes == 0)
	{
		memcpy(&originalFov, &requestedBits, sizeof(originalFov));
		memcpy(&scaledFov, &resultBits, sizeof(scaledFov));
	}
	++changes;
	if (role == LinkedCamera)
	{
		++linkedChanges;
		if (InterlockedExchange(&linkedLogged, 1) == 0)
			LogInfo("Camera FOV: first camera transition adjusted.");
	}
	return resultBits;
}

// A camera that becomes active may last have committed its FOV outside the
// rendered chain, for example the target of a new cut transition. With the lock
// on, give it the fixed angle at once rather than one frame later.
void __cdecl ActivateCamera(const uintptr_t* handle)
{
	if (!locked || !handle || !(handle[2] & 0x80000000u) || !handle[0])
		return;
	uint32_t lockedBits = 0;
	if (!ComputeFov(0x3F800000u, true, multiplier, &lockedBits))
		return;
	unsigned char* camera = reinterpret_cast<unsigned char*>(handle[0]);
	// Committed FOV, then both inputs: the projection and culling FOVs.
	static const size_t fields[] = {0x34, 0x160, 0x16C};
	bool wrote = false;
	for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
	{
		uint32_t bits = 0;
		memcpy(&bits, camera + fields[i], sizeof(bits));
		if (static_cast<int32_t>(bits) > 0 && bits < 0x7F800000u && bits != lockedBits)
		{
			memcpy(camera + fields[i], &lockedBits, sizeof(lockedBits));
			wrote = true;
		}
	}
	if (wrote)
	{
		++activations;
		if (InterlockedExchange(&activationLogged, 1) == 0)
			LogInfo("Camera FOV: first camera switch locked.");
	}
}

// Replaces MOVSS xmm1, [ecx+0x30]. The engine copies this value into both FOV
// inputs at camera+0x160/0x16c, then commits +0x160 as the camera's FOV at +0x34.
NAKED void Hook()
{
	__asm
	{
		push eax
		pushfd
		push eax
		push ecx
		push edx
		sub esp, 0x80
		movdqu [esp], xmm0
		movdqu [esp + 0x10], xmm1
		movdqu [esp + 0x20], xmm2
		movdqu [esp + 0x30], xmm3
		movdqu [esp + 0x40], xmm4
		movdqu [esp + 0x50], xmm5
		movdqu [esp + 0x60], xmm6
		movdqu [esp + 0x70], xmm7
		push dword ptr [ecx + 0x30]
		push ecx
		call adjustEntry
		add esp, 8
		mov [esp + 0x90], eax
		movdqu xmm0, [esp]
		movdqu xmm2, [esp + 0x20]
		movdqu xmm3, [esp + 0x30]
		movdqu xmm4, [esp + 0x40]
		movdqu xmm5, [esp + 0x50]
		movdqu xmm6, [esp + 0x60]
		movdqu xmm7, [esp + 0x70]
		add esp, 0x80
		pop edx
		pop ecx
		pop eax
		popfd
		movss xmm1, [esp]
		lea esp, [esp + 4]
		jmp continuation
	}
}

// Replaces FLD [edi+0x30]; MOV ecx, edi before FSTP [edi+0x34]: a second path
// that commits the requested FOV directly, used when a camera is activated.
NAKED void CommitHook()
{
	__asm
	{
		push eax
		pushfd
		push eax
		push ecx
		push edx
		sub esp, 0x80
		movdqu [esp], xmm0
		movdqu [esp + 0x10], xmm1
		movdqu [esp + 0x20], xmm2
		movdqu [esp + 0x30], xmm3
		movdqu [esp + 0x40], xmm4
		movdqu [esp + 0x50], xmm5
		movdqu [esp + 0x60], xmm6
		movdqu [esp + 0x70], xmm7
		push dword ptr [edi + 0x30]
		push edi
		call adjustEntry
		add esp, 8
		mov [esp + 0x90], eax
		movdqu xmm0, [esp]
		movdqu xmm1, [esp + 0x10]
		movdqu xmm2, [esp + 0x20]
		movdqu xmm3, [esp + 0x30]
		movdqu xmm4, [esp + 0x40]
		movdqu xmm5, [esp + 0x50]
		movdqu xmm6, [esp + 0x60]
		movdqu xmm7, [esp + 0x70]
		add esp, 0x80
		pop edx
		pop ecx
		pop eax
		popfd
		fld dword ptr [esp]
		lea esp, [esp + 4]
		mov ecx, edi
		jmp commitContinuation
	}
}

// Replaces MOV [edi+0x34], esi; MOV [ebp-4], -1 where the world stores the new
// active camera handle (esi).
NAKED void ActivateHook()
{
	__asm
	{
		mov [edi + 0x34], esi
		mov dword ptr [ebp - 4], 0xFFFFFFFF
		pushfd
		push eax
		push ecx
		push edx
		sub esp, 0x80
		movdqu [esp], xmm0
		movdqu [esp + 0x10], xmm1
		movdqu [esp + 0x20], xmm2
		movdqu [esp + 0x30], xmm3
		movdqu [esp + 0x40], xmm4
		movdqu [esp + 0x50], xmm5
		movdqu [esp + 0x60], xmm6
		movdqu [esp + 0x70], xmm7
		push esi
		call activateEntry
		add esp, 4
		movdqu xmm0, [esp]
		movdqu xmm1, [esp + 0x10]
		movdqu xmm2, [esp + 0x20]
		movdqu xmm3, [esp + 0x30]
		movdqu xmm4, [esp + 0x40]
		movdqu xmm5, [esp + 0x50]
		movdqu xmm6, [esp + 0x60]
		movdqu xmm7, [esp + 0x70]
		add esp, 0x80
		pop edx
		pop ecx
		pop eax
		popfd
		jmp activateContinuation
	}
}
}

static bool Matches(const void* address, const unsigned char* bytes, size_t size)
{
	return ac2_image::IsReadable(address, size) && memcmp(address, bytes, size) == 0;
}

static void RestoreJump(unsigned char* target, const unsigned char* original)
{
	DWORD oldProtect = 0;
	if (Unprotect_internal(target, 5, &oldProtect))
	{
		memcpy(target, original, 5);
		Protect_internal(target, 5, oldProtect);
	}
}

static bool WriteJump(unsigned char* target, void (*hook)(), const unsigned char* original)
{
	DWORD oldProtect = 0;
	if (!Unprotect_internal(target, 5, &oldProtect))
		return false;
	unsigned char jump[5] = {0xE9, 0, 0, 0, 0};
	const uint32_t displacement = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hook) - reinterpret_cast<uintptr_t>(target + 5));
	memcpy(jump + 1, &displacement, sizeof(displacement));
	memcpy(target, jump, sizeof(jump));
	if (!Protect_internal(target, sizeof(jump), oldProtect))
	{
		memcpy(target, original, sizeof(jump));
		Protect_internal(target, sizeof(jump), oldProtect);
		return false;
	}
	return true;
}

bool Install(HMODULE gameModule, float fovMultiplier, bool lockFov)
{
	// Check the exponent explicitly: MSVC builds with /fp:fast, where isfinite
	// and NaN comparisons alone are not a reliable configuration guard.
	uint32_t bits = 0;
	memcpy(&bits, &fovMultiplier, sizeof(bits));
	if ((bits & 0x7F800000) == 0x7F800000 || fovMultiplier < 0.5f || fovMultiplier > 2.0f)
	{
		LogWarn("FOVMultiplier must be a finite value from 0.5 through 2.0; FOV patch skipped.");
		return false;
	}
	if (!lockFov && fovMultiplier == 1.0f)
	{
		LogInfo("Camera FOV: game's own (multiplier 1.0).");
		return false;
	}
	if (!ac2_image::IsVerifiedSteamImage(gameModule))
	{
		LogWarn("FOV patch: this executable layout is not verified; other EaglePatch fixes remain enabled.");
		return false;
	}

	const uintptr_t base = reinterpret_cast<uintptr_t>(gameModule);
	const uintptr_t world = base + 0x1E10B84;
	const uintptr_t switching = base + 0x1E111B0;
	// Camera input copy: MOVSS xmm1, [ecx+0x30] into +0x160 and +0x16c.
	unsigned char* const copy = reinterpret_cast<unsigned char*>(base + 0xC71CB);
	static const unsigned char copyBytes[] = {
		0xF3, 0x0F, 0x10, 0x49, 0x30, 0x8B, 0x51, 0x3C, 0x89, 0x81, 0xEC, 0x01, 0x00, 0x00,
		0xB8, 0x01, 0x00, 0x00, 0x00, 0xF3, 0x0F, 0x11, 0x89, 0x60, 0x01, 0x00, 0x00
	};
	// Direct commit: FLD [edi+0x30]; MOV ecx, edi; FSTP [edi+0x34]; POP edi/esi/ebx.
	unsigned char* const commit = reinterpret_cast<unsigned char*>(base + 0xC7172);
	static const unsigned char commitBytes[] = {0xD9, 0x47, 0x30, 0x8B, 0xCF, 0xD9, 0x5F, 0x34, 0x5F, 0x5E, 0x5B};
	// World active-camera store: MOV [edi+0x34], esi; MOV [ebp-4], -1; OR eax, -1;
	// LOCK XADD [ebx], eax, after the release of the old handle read from +0x34.
	unsigned char* const activate = reinterpret_cast<unsigned char*>(base + 0xC660C);
	static const unsigned char activateBytes[] = {
		0x89, 0x77, 0x34, 0xC7, 0x45, 0xFC, 0xFF, 0xFF, 0xFF, 0xFF, 0x83, 0xC8, 0xFF, 0xF0, 0x0F, 0xC1, 0x03
	};
	static const unsigned char activateRead[] = {0x8B, 0x47, 0x34, 0x8D, 0x48, 0x04};
	// The active-camera getter owns the world global and camera handle offsets.
	unsigned char getter[] = {
		0xA1, 0, 0, 0, 0, 0x8B, 0x40, 0x34, 0x8B, 0x48, 0x08, 0x8B, 0x00, 0xC1, 0xF9, 0x1F, 0x23, 0xC1, 0xC3
	};
	memcpy(getter + 1, &world, sizeof(world));
	// The engine's blend chain walk: counts a camera's uses from the active camera.
	unsigned char chain[] = {
		0x55, 0x8B, 0xEC, 0x51, 0xA1, 0, 0, 0, 0, 0x8B, 0x48, 0x34, 0x8B, 0x41, 0x08, 0x56, 0x8B, 0x31, 0xC1, 0xF8, 0x1F, 0x23, 0xF0
	};
	memcpy(chain + 5, &world, sizeof(world));
	// Camera deactivation calls the chain walk, then spares the camera being
	// switched in; this owns that global.
	unsigned char deactivate[] = {
		0x56, 0x8B, 0xF1, 0x56, 0xE8, 0x37, 0xF5, 0xFF, 0xFF, 0x83, 0xC4, 0x04, 0x83, 0xF8, 0x01, 0x77, 0x23, 0x39, 0x35, 0, 0, 0, 0
	};
	memcpy(deactivate + 19, &switching, sizeof(switching));
	if (!Matches(copy, copyBytes, sizeof(copyBytes)) || !Matches(commit, commitBytes, sizeof(commitBytes)) ||
		(lockFov && (!Matches(activate, activateBytes, sizeof(activateBytes)) ||
			!Matches(activate - 0x24, activateRead, sizeof(activateRead)))) ||
		!Matches(reinterpret_cast<const void*>(base + 0xC7360), getter, sizeof(getter)) ||
		!Matches(reinterpret_cast<const void*>(base + 0xC7380), chain, sizeof(chain)) ||
		!Matches(reinterpret_cast<const void*>(base + 0xC7E40), deactivate, sizeof(deactivate)) ||
		!ac2_image::IsReadable(reinterpret_cast<const void*>(world), sizeof(uintptr_t)) ||
		!ac2_image::IsReadable(reinterpret_cast<const void*>(switching), sizeof(uintptr_t)))
	{
		LogWarn("FOV patch: camera code changed or already hooked; skipped.");
		return false;
	}
	detail::multiplier = fovMultiplier;
	detail::locked = lockFov;
	detail::worldPointer = world;
	detail::switchingCamera = switching;
	detail::chainCount = base + 0xC7380;
	detail::continuation = reinterpret_cast<uintptr_t>(copy + 5);
	detail::commitContinuation = reinterpret_cast<uintptr_t>(commit + 5);
	detail::activateContinuation = reinterpret_cast<uintptr_t>(activate + 10);
	bool installed = WriteJump(copy, &detail::Hook, copyBytes);
	if (installed && !WriteJump(commit, &detail::CommitHook, commitBytes))
	{
		RestoreJump(copy, copyBytes);
		installed = false;
	}
	if (installed && lockFov && !WriteJump(activate, &detail::ActivateHook, activateBytes))
	{
		RestoreJump(commit, commitBytes);
		RestoreJump(copy, copyBytes);
		installed = false;
	}
	if (!installed)
	{
		detail::continuation = detail::commitContinuation = detail::activateContinuation = 0;
		LogWarn("FOV patch: could not patch camera code; original instructions kept.");
		return false;
	}
	LogInfo("FOVMultiplier: %.3f (active camera and camera transitions; %s).", fovMultiplier, lockFov ? "fixed gameplay FOV" : "dynamic FOV");
	return true;
}

void LogSummary()
{
	if (detail::changes)
		LogInfo("Camera FOV input: %.4f -> %.4f (%u updates, %u in camera transitions, %u camera switches locked).",
			detail::originalFov, detail::scaledFov, static_cast<unsigned int>(detail::changes),
			static_cast<unsigned int>(detail::linkedChanges), static_cast<unsigned int>(detail::activations));
}
}
