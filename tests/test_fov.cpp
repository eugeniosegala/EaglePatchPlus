#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <limits>

#include "../EaglePatch/src/ac2_fov.h"
#include "../EaglePatch/shared/logger.h"

static int failures = 0;
#define CHECK(expression) Check((expression), #expression, __LINE__)
static void Check(bool passed, const char* expression, int line)
{
	if (!passed)
	{
		fprintf(stderr, "Line %d: %s\n", line, expression);
		++failures;
	}
}

static uint32_t registers[9];
static uint32_t xmmSeed[32];
static uint32_t xmmSnapshot[32];
static uint16_t fpuBefore;
static uint16_t fpuAfter;
static uintptr_t savedEsp;
static uintptr_t world[14];
static uintptr_t handle[3];
static uintptr_t worldAddress;
static uintptr_t switching;
static uintptr_t linkedCamera;
static unsigned int chainCalls;

// Stands in for the engine's chain walk. It clobbers every scratch register the
// trampolines must preserve around the call.
static int __cdecl FakeChainCount(const void* camera)
{
	++chainCalls;
	__asm
	{
		xorps xmm0, xmm0
		xorps xmm1, xmm1
		xorps xmm2, xmm2
		xorps xmm3, xmm3
		xorps xmm4, xmm4
		xorps xmm5, xmm5
		xorps xmm6, xmm6
		xorps xmm7, xmm7
		mov ecx, 0xDEADBEEF
		mov edx, 0xFEEDFACE
	}
	return reinterpret_cast<uintptr_t>(camera) == linkedCamera ? 1 : 0;
}

__declspec(naked) static void ReturnFromHook()
{
	__asm { ret }
}

__declspec(naked) static void CommitTail()
{
	__asm
	{
		fstp dword ptr [edi + 0x34]
		ret
	}
}

__declspec(naked) static void CaptureHook()
{
	__asm
	{
		mov registers, eax
		mov registers[4], ebx
		mov registers[8], ecx
		mov registers[12], edx
		mov registers[16], esi
		mov registers[20], edi
		mov registers[24], ebp
		mov registers[28], esp
		pushfd
		pop registers[32]
		fnstsw fpuAfter
		movdqu xmmSnapshot, xmm0
		movdqu xmmSnapshot[16], xmm1
		movdqu xmmSnapshot[32], xmm2
		movdqu xmmSnapshot[48], xmm3
		movdqu xmmSnapshot[64], xmm4
		movdqu xmmSnapshot[80], xmm5
		movdqu xmmSnapshot[96], xmm6
		movdqu xmmSnapshot[112], xmm7
		popfd
		pop edi
		pop esi
		pop ebx
		pop ebp
		ret
	}
}

static uintptr_t hookEntry;
static void (*captureEntry)() = &CaptureHook;

__declspec(naked) static void SeedXmm()
{
	__asm
	{
		movdqu xmm0, xmmSeed
		movdqu xmm1, xmmSeed[16]
		movdqu xmm2, xmmSeed[32]
		movdqu xmm3, xmmSeed[48]
		movdqu xmm4, xmmSeed[64]
		movdqu xmm5, xmmSeed[80]
		movdqu xmm6, xmmSeed[96]
		movdqu xmm7, xmmSeed[112]
		ret
	}
}

static void (*seedEntry)() = &SeedXmm;

// Camera input copy: the camera is in ecx.
__declspec(naked) static void RunCamera(void* camera)
{
	__asm
	{
		push ebp
		push ebx
		push esi
		push edi
		pushfd
		mov ecx, [esp + 24]
		call seedEntry
		mov eax, 0x10203040
		mov ebx, 0x11223344
		mov edx, 0x22334455
		mov esi, 0x33445566
		mov edi, 0x44556677
		mov ebp, 0x55667788
		fnclex
		fnstsw fpuBefore
		mov savedEsp, esp
		push 0x246
		popfd
		call hookEntry
		jmp captureEntry
	}
}

// Direct commit: the camera is in edi and ecx is overwritten with it.
__declspec(naked) static void RunCommit(void* camera)
{
	__asm
	{
		push ebp
		push ebx
		push esi
		push edi
		pushfd
		mov edi, [esp + 24]
		call seedEntry
		mov eax, 0x10203040
		mov ebx, 0x11223344
		mov ecx, 0x66778899
		mov edx, 0x22334455
		mov esi, 0x33445566
		mov ebp, 0x55667788
		fnclex
		fnstsw fpuBefore
		mov savedEsp, esp
		push 0x246
		popfd
		call hookEntry
		jmp captureEntry
	}
}

// Active-camera store: world in edi, new handle in esi, frame in ebp.
__declspec(naked) static void RunActivate(void* worldObject, void* handleObject, void* frame)
{
	__asm
	{
		push ebp
		push ebx
		push esi
		push edi
		pushfd
		mov edi, [esp + 24]
		mov esi, [esp + 28]
		mov ebp, [esp + 32]
		call seedEntry
		mov eax, 0x10203040
		mov ebx, 0x11223344
		mov ecx, 0x66778899
		mov edx, 0x22334455
		fnclex
		fnstsw fpuBefore
		mov savedEsp, esp
		push 0x246
		popfd
		call hookEntry
		jmp captureEntry
	}
}

static uint32_t Bits(float value)
{
	uint32_t bits = 0;
	memcpy(&bits, &value, sizeof(bits));
	return bits;
}

static float Expected(float request, float multiplier, bool lockFov)
{
	float value = lockFov ? 0.768f : request;
	value *= multiplier;
	return value < 0.05f ? 0.05f : (value > 1.5f ? 1.5f : value);
}

enum CameraState { Active, Linked, Switching, OtherCamera, NullWorld, NullHandle, InvalidHandle };

static void PrepareWorld(uint32_t* camera, CameraState state = Active)
{
	static uint32_t otherCamera[128];
	memset(world, 0, sizeof(world));
	worldAddress = reinterpret_cast<uintptr_t>(world);
	world[0x34 / 4] = reinterpret_cast<uintptr_t>(handle);
	handle[0] = reinterpret_cast<uintptr_t>(state == Active ? camera : otherCamera);
	handle[1] = 0;
	handle[2] = 0x80000000;
	switching = 0;
	linkedCamera = 0;
	chainCalls = 0;
	if (state == Linked)
		linkedCamera = reinterpret_cast<uintptr_t>(camera);
	else if (state == Switching)
		switching = reinterpret_cast<uintptr_t>(camera);
	else if (state == NullWorld)
		worldAddress = 0;
	else if (state == NullHandle)
		world[0x34 / 4] = 0;
	else if (state == InvalidHandle)
		handle[2] = 0x40000000;
	ac2_fov::detail::worldPointer = reinterpret_cast<uintptr_t>(&worldAddress);
	ac2_fov::detail::switchingCamera = reinterpret_cast<uintptr_t>(&switching);
	ac2_fov::detail::chainCount = reinterpret_cast<uintptr_t>(&FakeChainCount);
}

static void ResetCounters()
{
	ac2_fov::detail::changes = 0;
	ac2_fov::detail::linkedChanges = 0;
	ac2_fov::detail::activations = 0;
}

static void CheckXmm(int changedIndex, float expected)
{
	for (int i = 0; i < 32; ++i)
	{
		if (changedIndex >= 0 && i == changedIndex * 4)
			CHECK(xmmSnapshot[i] == Bits(expected));
		else if (changedIndex >= 0 && i > changedIndex * 4 && i < changedIndex * 4 + 4)
			CHECK(xmmSnapshot[i] == 0); // Displaced MOVSS clears the upper lanes.
		else
			CHECK(xmmSnapshot[i] == xmmSeed[i]);
	}
	// The x87 stack stays balanced: same top of stack, no stack fault.
	CHECK((fpuAfter & 0x3800) == (fpuBefore & 0x3800));
	CHECK((fpuAfter & 0x40) == 0);
}

static void CheckCameraRegisters(void* camera, float expected, bool installed)
{
	CHECK(registers[0] == (installed ? 1u : 0x10203040));
	CHECK(registers[1] == 0x11223344);
	CHECK(registers[2] == reinterpret_cast<uintptr_t>(camera));
	CHECK(registers[3] == (installed ? static_cast<uint32_t*>(camera)[0x3C / 4] : 0x22334455));
	CHECK(registers[4] == 0x33445566);
	CHECK(registers[5] == 0x44556677);
	CHECK(registers[6] == 0x55667788);
	CHECK(registers[7] == savedEsp);
	CHECK((registers[8] & 0xCD5) == 0x44);
	CheckXmm(1, expected);
}

static void CheckCommitRegisters(void* camera)
{
	CHECK(registers[0] == 0x10203040);
	CHECK(registers[1] == 0x11223344);
	CHECK(registers[2] == reinterpret_cast<uintptr_t>(camera));
	CHECK(registers[3] == 0x22334455);
	CHECK(registers[4] == 0x33445566);
	CHECK(registers[5] == reinterpret_cast<uintptr_t>(camera));
	CHECK(registers[6] == 0x55667788);
	CHECK(registers[7] == savedEsp);
	CHECK((registers[8] & 0xCD5) == 0x44);
	CheckXmm(-1, 0);
}

static void TestComputeFov()
{
	uint32_t result = 0;
	CHECK(ac2_fov::detail::ComputeFov(Bits(0.768f), false, 1.25f, &result) && result == Bits(0.768f * 1.25f));
	CHECK(ac2_fov::detail::ComputeFov(Bits(1.4f), false, 2.0f, &result) && result == Bits(1.5f));
	CHECK(ac2_fov::detail::ComputeFov(Bits(0.06f), false, 0.5f, &result) && result == Bits(0.05f));
	CHECK(ac2_fov::detail::ComputeFov(Bits(0.4f), true, 1.25f, &result) && result == Bits(0.768f * 1.25f));
	CHECK(ac2_fov::detail::ComputeFov(Bits(2.0f), true, 1.25f, &result) && result == Bits(0.768f * 1.25f));
	CHECK(ac2_fov::detail::ComputeFov(Bits(0.02f), true, 2.0f, &result) && result == Bits(1.5f));
	const float kept[] = {0.02f, 1.6f};
	for (float request : kept)
		CHECK(!ac2_fov::detail::ComputeFov(Bits(request), false, 1.25f, &result));
	const float invalid[] = {0.0f, -0.0f, -0.7f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
	for (float request : invalid)
	{
		CHECK(!ac2_fov::detail::ComputeFov(Bits(request), false, 1.25f, &result));
		CHECK(!ac2_fov::detail::ComputeFov(Bits(request), true, 1.25f, &result));
	}
}

static void TestHook(float input, float multiplier, bool lockFov, CameraState state)
{
	uint32_t camera[128];
	for (unsigned int i = 0; i < 128; ++i)
		camera[i] = 0x12340000 + i;
	camera[0x30 / 4] = Bits(input);
	uint32_t before[128];
	memcpy(before, camera, sizeof(camera));
	PrepareWorld(camera, state);
	const bool rendered = state == Active || state == Linked || state == Switching;
	uint32_t computed = 0;
	const bool changed = rendered && ac2_fov::detail::ComputeFov(Bits(input), lockFov, multiplier, &computed);
	float expected = input;
	if (changed)
		memcpy(&expected, &computed, sizeof(expected));
	ac2_fov::detail::continuation = reinterpret_cast<uintptr_t>(&ReturnFromHook);
	ac2_fov::detail::multiplier = multiplier;
	ac2_fov::detail::locked = lockFov;
	ResetCounters();
	hookEntry = reinterpret_cast<uintptr_t>(&ac2_fov::detail::Hook);
	for (unsigned int repeat = 1; repeat <= 2; ++repeat)
	{
		RunCamera(camera);
		CheckCameraRegisters(camera, expected, false);
		CHECK(memcmp(camera, before, sizeof(camera)) == 0);
		CHECK(ac2_fov::detail::changes == (changed ? repeat : 0));
		CHECK(ac2_fov::detail::linkedChanges == (changed && state != Active ? repeat : 0));
	}
	// Only a camera outside the active camera and switch slot needs the chain walk.
	CHECK(chainCalls == (state == Linked || state == OtherCamera ? 2u : 0u));
	if (changed)
	{
		CHECK(Bits(ac2_fov::detail::originalFov) == Bits(input));
		CHECK(Bits(ac2_fov::detail::scaledFov) == Bits(expected));
	}
}

static void TestCommit(float input, float multiplier, bool lockFov, CameraState state)
{
	uint32_t camera[128];
	for (unsigned int i = 0; i < 128; ++i)
		camera[i] = 0x12340000 + i;
	camera[0x30 / 4] = Bits(input);
	PrepareWorld(camera, state);
	const bool rendered = state == Active || state == Linked || state == Switching;
	uint32_t computed = 0;
	const bool changed = rendered && ac2_fov::detail::ComputeFov(Bits(input), lockFov, multiplier, &computed);
	ac2_fov::detail::commitContinuation = reinterpret_cast<uintptr_t>(&CommitTail);
	ac2_fov::detail::multiplier = multiplier;
	ac2_fov::detail::locked = lockFov;
	ResetCounters();
	hookEntry = reinterpret_cast<uintptr_t>(&ac2_fov::detail::CommitHook);
	RunCommit(camera);
	CheckCommitRegisters(camera);
	CHECK(camera[0x30 / 4] == Bits(input));
	CHECK(camera[0x34 / 4] == (changed ? computed : Bits(input)));
	CHECK(ac2_fov::detail::changes == (changed ? 1u : 0u));
}

static void TestActivate(bool lockFov, float multiplier)
{
	uint32_t camera[128];
	for (unsigned int i = 0; i < 128; ++i)
		camera[i] = 0x12340000 + i;
	camera[0x34 / 4] = Bits(0.768f);
	camera[0x160 / 4] = Bits(0.6f);
	camera[0x16C / 4] = Bits(std::numeric_limits<float>::quiet_NaN());
	uintptr_t activeWorld[16] = {};
	activeWorld[0x34 / 4] = 0x0BADF00D;
	uintptr_t newHandle[3] = {reinterpret_cast<uintptr_t>(camera), 0, 0x80000000};
	uint32_t frame[4] = {0x11111111, 0x22222222, 0x33333333, 0x44444444};
	ac2_fov::detail::activateContinuation = reinterpret_cast<uintptr_t>(&ReturnFromHook);
	ac2_fov::detail::multiplier = multiplier;
	ac2_fov::detail::locked = lockFov;
	ResetCounters();
	hookEntry = reinterpret_cast<uintptr_t>(&ac2_fov::detail::ActivateHook);
	RunActivate(activeWorld, newHandle, &frame[2]);
	CHECK(activeWorld[0x34 / 4] == reinterpret_cast<uintptr_t>(newHandle));
	CHECK(frame[1] == 0xFFFFFFFF);
	CHECK(frame[0] == 0x11111111 && frame[2] == 0x33333333 && frame[3] == 0x44444444);
	const uint32_t fixed = Bits(Expected(0, multiplier, true));
	CHECK(camera[0x34 / 4] == (lockFov ? fixed : Bits(0.768f)));
	CHECK(camera[0x160 / 4] == (lockFov ? fixed : Bits(0.6f)));
	CHECK(camera[0x16C / 4] == Bits(std::numeric_limits<float>::quiet_NaN())); // Invalid inputs stay.
	CHECK(ac2_fov::detail::activations == (lockFov ? 1u : 0u));
	CHECK(registers[0] == 0x10203040);
	CHECK(registers[1] == 0x11223344);
	CHECK(registers[2] == 0x66778899);
	CHECK(registers[3] == 0x22334455);
	CHECK(registers[4] == reinterpret_cast<uintptr_t>(newHandle));
	CHECK(registers[5] == reinterpret_cast<uintptr_t>(activeWorld));
	CHECK(registers[6] == reinterpret_cast<uintptr_t>(&frame[2]));
	CHECK(registers[7] == savedEsp);
	CHECK((registers[8] & 0xCD5) == 0x44);
	CheckXmm(-1, 0);

	// An empty or released handle leaves the camera alone.
	camera[0x34 / 4] = Bits(0.768f);
	newHandle[2] = 0;
	ResetCounters();
	RunActivate(activeWorld, newHandle, &frame[2]);
	CHECK(camera[0x34 / 4] == Bits(0.768f));
	CHECK(ac2_fov::detail::activations == 0);
}

static const unsigned char copySignature[] = {
	0xF3, 0x0F, 0x10, 0x49, 0x30, 0x8B, 0x51, 0x3C, 0x89, 0x81, 0xEC, 0x01, 0x00, 0x00,
	0xB8, 0x01, 0x00, 0x00, 0x00, 0xF3, 0x0F, 0x11, 0x89, 0x60, 0x01, 0x00, 0x00
};
static const unsigned char commitSignature[] = {0xD9, 0x47, 0x30, 0x8B, 0xCF, 0xD9, 0x5F, 0x34, 0x5F, 0x5E, 0x5B};
static const unsigned char activateSignature[] = {
	0x89, 0x77, 0x34, 0xC7, 0x45, 0xFC, 0xFF, 0xFF, 0xFF, 0xFF, 0x83, 0xC8, 0xFF, 0xF0, 0x0F, 0xC1, 0x03
};
static const unsigned char activateRead[] = {0x8B, 0x47, 0x34, 0x8D, 0x48, 0x04};

struct Signature
{
	unsigned char* address;
	unsigned char bytes[32];
	size_t size;
	bool lockOnly;
};

static uintptr_t JumpTarget(const unsigned char* site)
{
	uint32_t displacement = 0;
	memcpy(&displacement, site + 1, sizeof(displacement));
	return reinterpret_cast<uintptr_t>(site + 5) + displacement;
}

static void TestInstallation(float multiplier, bool lockFov)
{
	unsigned char* image = static_cast<unsigned char*>(VirtualAlloc(NULL, 0x2190000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
	CHECK(image != NULL);
	if (!image)
		return;
	IMAGE_DOS_HEADER* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image);
	dos->e_magic = IMAGE_DOS_SIGNATURE;
	dos->e_lfanew = sizeof(*dos);
	IMAGE_NT_HEADERS32* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(image + dos->e_lfanew);
	nt->Signature = IMAGE_NT_SIGNATURE;
	nt->FileHeader.Machine = IMAGE_FILE_MACHINE_I386;
	nt->FileHeader.TimeDateStamp = 0x5925BA62;
	nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
	nt->OptionalHeader.SizeOfImage = 0x2190000;
	const uintptr_t worldSlot = reinterpret_cast<uintptr_t>(image + 0x1E10B84);
	const uintptr_t switchSlot = reinterpret_cast<uintptr_t>(image + 0x1E111B0);
	unsigned char* copy = image + 0xC71CB;
	unsigned char* commit = image + 0xC7172;
	unsigned char* activate = image + 0xC660C;

	Signature signatures[7] = {};
	signatures[0].address = copy;
	memcpy(signatures[0].bytes, copySignature, signatures[0].size = sizeof(copySignature));
	signatures[1].address = commit;
	memcpy(signatures[1].bytes, commitSignature, signatures[1].size = sizeof(commitSignature));
	signatures[2].address = activate;
	memcpy(signatures[2].bytes, activateSignature, signatures[2].size = sizeof(activateSignature));
	signatures[2].lockOnly = true;
	signatures[3].address = activate - 0x24;
	memcpy(signatures[3].bytes, activateRead, signatures[3].size = sizeof(activateRead));
	signatures[3].lockOnly = true;
	const unsigned char getter[] = {0xA1, 0, 0, 0, 0, 0x8B, 0x40, 0x34, 0x8B, 0x48, 0x08, 0x8B, 0x00, 0xC1, 0xF9, 0x1F, 0x23, 0xC1, 0xC3};
	signatures[4].address = image + 0xC7360;
	memcpy(signatures[4].bytes, getter, signatures[4].size = sizeof(getter));
	memcpy(signatures[4].bytes + 1, &worldSlot, sizeof(worldSlot));
	const unsigned char chain[] = {
		0x55, 0x8B, 0xEC, 0x51, 0xA1, 0, 0, 0, 0, 0x8B, 0x48, 0x34, 0x8B, 0x41, 0x08, 0x56, 0x8B, 0x31, 0xC1, 0xF8, 0x1F, 0x23, 0xF0
	};
	signatures[5].address = image + 0xC7380;
	memcpy(signatures[5].bytes, chain, signatures[5].size = sizeof(chain));
	memcpy(signatures[5].bytes + 5, &worldSlot, sizeof(worldSlot));
	const unsigned char deactivate[] = {
		0x56, 0x8B, 0xF1, 0x56, 0xE8, 0x37, 0xF5, 0xFF, 0xFF, 0x83, 0xC4, 0x04, 0x83, 0xF8, 0x01, 0x77, 0x23, 0x39, 0x35, 0, 0, 0, 0
	};
	signatures[6].address = image + 0xC7E40;
	memcpy(signatures[6].bytes, deactivate, signatures[6].size = sizeof(deactivate));
	memcpy(signatures[6].bytes + 19, &switchSlot, sizeof(switchSlot));
	for (const Signature& signature : signatures)
		memcpy(signature.address, signature.bytes, signature.size);
	// Let the installed code run up to its last original instruction.
	copy[sizeof(copySignature)] = 0xC3;

	HMODULE module = reinterpret_cast<HMODULE>(image);
	CHECK(!ac2_fov::Install(NULL, 1.2f));
	CHECK(!ac2_fov::Install(module, 1.0f));
	CHECK(!ac2_fov::Install(module, 0.0f));
	CHECK(!ac2_fov::Install(module, -1.0f));
	CHECK(!ac2_fov::Install(module, 0.49f));
	CHECK(!ac2_fov::Install(module, 2.01f));
	CHECK(!ac2_fov::Install(module, std::numeric_limits<float>::quiet_NaN()));
	CHECK(!ac2_fov::Install(module, std::numeric_limits<float>::infinity()));
	CHECK(!ac2_fov::Install(module, -std::numeric_limits<float>::infinity()));
	nt->FileHeader.TimeDateStamp ^= 1;
	CHECK(!ac2_fov::Install(module, 1.2f, lockFov));
	nt->FileHeader.TimeDateStamp ^= 1;
	// Every verified byte guards the whole patch: nothing is written on a mismatch.
	for (const Signature& signature : signatures)
	{
		for (size_t i = 0; i < signature.size; ++i)
		{
			signature.address[i] ^= 1;
			CHECK(ac2_fov::Install(module, multiplier, lockFov) == false || (!lockFov && signature.lockOnly));
			if (!lockFov && signature.lockOnly)
			{
				// Without the lock the activation store is neither checked nor patched.
				memcpy(copy, copySignature, sizeof(copySignature));
				memcpy(commit, commitSignature, sizeof(commitSignature));
			}
			signature.address[i] ^= 1;
			for (const Signature& other : signatures)
				CHECK(memcmp(other.address, other.bytes, other.size) == 0);
		}
	}
	copy[0] = 0xE9;
	CHECK(!ac2_fov::Install(module, multiplier, lockFov));
	memcpy(copy, copySignature, sizeof(copySignature));

	DWORD oldProtect = 0;
	CHECK(VirtualProtect(image + 0xC6000, 0x2000, PAGE_EXECUTE_READ, &oldProtect) != 0);
	CHECK(ac2_fov::Install(module, multiplier, lockFov));
	CHECK(copy[0] == 0xE9 && commit[0] == 0xE9);
	CHECK(memcmp(copy + 5, copySignature + 5, sizeof(copySignature) - 5) == 0);
	CHECK(memcmp(commit + 5, commitSignature + 5, sizeof(commitSignature) - 5) == 0);
	CHECK(JumpTarget(copy) == reinterpret_cast<uintptr_t>(&ac2_fov::detail::Hook));
	CHECK(JumpTarget(commit) == reinterpret_cast<uintptr_t>(&ac2_fov::detail::CommitHook));
	CHECK(ac2_fov::detail::continuation == reinterpret_cast<uintptr_t>(copy + 5));
	CHECK(ac2_fov::detail::commitContinuation == reinterpret_cast<uintptr_t>(commit + 5));
	CHECK(ac2_fov::detail::chainCount == reinterpret_cast<uintptr_t>(image + 0xC7380));
	CHECK(ac2_fov::detail::switchingCamera == switchSlot);
	CHECK(ac2_fov::detail::worldPointer == worldSlot);
	if (lockFov)
	{
		CHECK(activate[0] == 0xE9);
		CHECK(JumpTarget(activate) == reinterpret_cast<uintptr_t>(&ac2_fov::detail::ActivateHook));
		CHECK(ac2_fov::detail::activateContinuation == reinterpret_cast<uintptr_t>(activate + 10));
		CHECK(memcmp(activate + 5, activateSignature + 5, sizeof(activateSignature) - 5) == 0);
	}
	else
		CHECK(memcmp(activate, activateSignature, sizeof(activateSignature)) == 0);
	MEMORY_BASIC_INFORMATION memory = {};
	CHECK(VirtualQuery(copy, &memory, sizeof(memory)) == sizeof(memory) && memory.Protect == PAGE_EXECUTE_READ);
	CHECK(VirtualQuery(activate, &memory, sizeof(memory)) == sizeof(memory) && memory.Protect == PAGE_EXECUTE_READ);
	CHECK(!ac2_fov::Install(module, 1.5f, lockFov));
	CHECK(ac2_fov::detail::multiplier == multiplier);

	// Execute the installed jumps and the real engine instructions that follow,
	// not only direct calls to the hooks. The engine's chain walk is replaced by
	// the test double; stop each site after its displaced instructions.
	CHECK(VirtualProtect(image + 0xC6000, 0x2000, PAGE_EXECUTE_READWRITE, &oldProtect) != 0);
	commit[8] = 0xC3;
	activate[10] = 0xC3;
	uint32_t camera[128] = {};
	PrepareWorld(camera);
	ac2_fov::detail::worldPointer = worldSlot;
	memcpy(image + 0x1E10B84, &worldAddress, sizeof(worldAddress));
	ac2_fov::detail::switchingCamera = switchSlot;
	ResetCounters();
	const float requests[] = {0.768f, 0.4f, 1.2f, 0.02f, 2.0f};
	unsigned int changed = 0;
	for (float request : requests)
	{
		camera[0x30 / 4] = Bits(request);
		const bool scaled = lockFov || (request >= 0.05f && request <= 1.5f);
		const float expected = scaled ? Expected(request, multiplier, lockFov) : request;
		changed += scaled ? 1 : 0;
		hookEntry = reinterpret_cast<uintptr_t>(copy);
		RunCamera(camera);
		CheckCameraRegisters(camera, expected, true);
		CHECK(camera[0x30 / 4] == Bits(request));
		CHECK(camera[0x160 / 4] == Bits(expected));
		CHECK(camera[0x1EC / 4] == 0x10203040);
		hookEntry = reinterpret_cast<uintptr_t>(commit);
		RunCommit(camera);
		CheckCommitRegisters(camera);
		CHECK(camera[0x34 / 4] == Bits(expected));
	}
	CHECK(ac2_fov::detail::changes == changed * 2);
	const float invalid[] = {0.0f, -1.0f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
	for (float request : invalid)
	{
		camera[0x30 / 4] = Bits(request);
		hookEntry = reinterpret_cast<uintptr_t>(copy);
		RunCamera(camera);
		CheckCameraRegisters(camera, request, true);
	}
	// A blend's source or target is reached through the engine's chain walk.
	uint32_t blended[128] = {};
	blended[0x30 / 4] = Bits(0.6f);
	linkedCamera = reinterpret_cast<uintptr_t>(blended);
	hookEntry = reinterpret_cast<uintptr_t>(copy);
	RunCamera(blended);
	CHECK(blended[0x160 / 4] == Bits(Expected(0.6f, multiplier, lockFov)));
	CHECK(ac2_fov::detail::linkedChanges == 1);
	// Cameras outside the rendered chain keep their own angle.
	uint32_t other[128] = {};
	other[0x30 / 4] = Bits(0.4f);
	RunCamera(other);
	CHECK(other[0x160 / 4] == Bits(0.4f));
	hookEntry = reinterpret_cast<uintptr_t>(commit);
	RunCommit(other);
	CHECK(other[0x34 / 4] == Bits(0.4f));
	if (lockFov)
	{
		uint32_t incoming[128] = {};
		incoming[0x34 / 4] = Bits(0.768f);
		uintptr_t incomingHandle[3] = {reinterpret_cast<uintptr_t>(incoming), 0, 0x80000000};
		uintptr_t activeWorld[16] = {};
		uint32_t frame[4] = {};
		hookEntry = reinterpret_cast<uintptr_t>(activate);
		RunActivate(activeWorld, incomingHandle, &frame[2]);
		CHECK(activeWorld[0x34 / 4] == reinterpret_cast<uintptr_t>(incomingHandle));
		CHECK(frame[1] == 0xFFFFFFFF);
		CHECK(incoming[0x34 / 4] == Bits(Expected(0, multiplier, true)));
	}
	VirtualFree(image, 0, MEM_RELEASE);
}

int main()
{
	InitLogging(NULL, false, false);
	for (unsigned int i = 0; i < 32; ++i)
		xmmSeed[i] = 0x10203040 + i;
	TestComputeFov();
	const CameraState states[] = {Active, Linked, Switching, OtherCamera, NullWorld, NullHandle, InvalidHandle};
	for (CameraState state : states)
	{
		TestHook(0.768f, 1.2f, false, state);
		TestHook(0.768f, 1.25f, true, state);
		TestCommit(0.768f, 1.2f, false, state);
		TestCommit(0.4f, 1.25f, true, state);
	}
	TestHook(0.768f, 0.5f, false, Active);
	TestHook(1.4f, 2.0f, false, Linked);
	TestHook(0.06f, 0.5f, false, Switching);
	const float kept[] = {0.0f, -0.7f, 1.6f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
	for (float request : kept)
	{
		TestHook(request, 1.2f, false, Active);
		TestHook(request, 1.2f, false, Linked);
		TestCommit(request, 1.2f, false, Active);
	}
	TestActivate(true, 1.25f);
	TestActivate(false, 1.25f);
	TestInstallation(1.2f, false);
	TestInstallation(1.0f, true);
	TestInstallation(1.25f, true);
	ShutdownLogging();
	if (failures)
		return 1;
	puts("FOV tests passed: rendered camera chain, transition and switch paths, real x86 hooks and installed jumps, CPU state, angle limits and executable guards.");
	return 0;
}
