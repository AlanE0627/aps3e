// Compares the NEON code of the FIFA 14 build with plain code, and measures both. Runs on an ARM machine in apk.yml
#include "f14_neon.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
using u32 = uint32_t;
#include "luts.inc" // The two tables, cut out of SPUThread.cpp

#define PLAIN __attribute__((noinline))

PLAIN uint32x4_t lut_plain(const u32* lut, uint32x4_t i)
{
	uint32x4_t r = vdupq_n_u32(0);
	r = vsetq_lane_u32(lut[vgetq_lane_u32(i, 0)], r, 0);
	r = vsetq_lane_u32(lut[vgetq_lane_u32(i, 1)], r, 1);
	r = vsetq_lane_u32(lut[vgetq_lane_u32(i, 2)], r, 2);
	return vsetq_lane_u32(lut[vgetq_lane_u32(i, 3)], r, 3);
}

// Same steps as spu_fraction_lut() in SPULLVMRecompiler.cpp
template <int N>
__attribute__((noinline)) uint32x4_t lut_table(const uint8_t* planes, uint32x4_t i)
{
	const uint8x16_t index = vreinterpretq_u8_u32(vorrq_u32(vmulq_n_u32(i, 0x010101), vdupq_n_u32(N == 32 ? 0xff402000 : 0xff804000)));
	uint8x16_t r = vqtbl4q_u8(vld1q_u8_x4(planes), index);

	if constexpr (N == 32)
	{
		r = vqtbx2q_u8(r, vld1q_u8_x2(planes + 64), vsubq_u8(index, vdupq_n_u8(64)));
	}
	else
	{
		r = vqtbx4q_u8(r, vld1q_u8_x4(planes + 64), vsubq_u8(index, vdupq_n_u8(64)));
		r = vqtbx4q_u8(r, vld1q_u8_x4(planes + 128), vsubq_u8(index, vdupq_n_u8(128)));
	}

	return vreinterpretq_u32_u8(r);
}

template <typename F>
double ns(F f)
{
	const auto t = std::chrono::steady_clock::now();
	for (int i = 0; i < 2000000; i++) f(i);
	return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t).count() / 2000000;
}

int bad = 0;
#define CHECK(x) do { if (!(x)) { bad++; std::printf("FAILED line %d: %s\n", __LINE__, #x); } } while (0)

template <int N>
void test_lut(const u32* lut)
{
	uint8_t planes[N * 3];
	for (int i = 0; i < N * 3; i++) planes[i] = lut[i % N] >> (i / N * 8);
	bool ok = true;
	for (int i = 0; i < N * N; i++)
	{
		const u32 idx[4]{u32(i % N), u32(i / N), u32(N - 1 - i % N), u32((i * 7 + 3) % N)};
		const uint32x4_t v = vld1q_u32(idx);
		ok &= vminvq_u32(vceqq_u32(lut_plain(lut, v), lut_table<N>(planes, v))) != 0;
	}
	CHECK(ok);
	uint32x4_t a = vdupq_n_u32(1), b = a;
	const uint32x4_t m = vdupq_n_u32(N - 1);
	const double p = ns([&](int) { a = vandq_u32(lut_plain(lut, a), m); });
	const double t = ns([&](int) { b = vandq_u32(lut_table<N>(planes, b), m); });
	CHECK(vaddvq_u32(a) == vaddvq_u32(b));
	std::printf("table of %d: one by one %.2f ns, at once %.2f ns\n", N, p, t);
}

template <typename T>
PLAIN uint64_t indices_plain(T* dst, const T* src, u32 count, T restart, bool use_restart)
{
	T min = -1, max = 0;
	for (u32 i = 0; i < count; i++)
	{
		const T x = sizeof(T) == 2 ? __builtin_bswap16(src[i]) : __builtin_bswap32(src[i]);
		if (use_restart && x == restart) { dst[i] = -1; continue; }
		if (x < min) min = x;
		if (x > max) max = x;
		dst[i] = x;
	}
	return uint64_t{max} << 32 | min;
}

int main()
{
	test_lut<32>(spu_frest_fraction_lut);
	test_lut<64>(spu_frsqest_fraction_lut);

	std::mt19937 rng(1);
	for (int n = 0; n < 4000; n++)
	{
		const u32 count = rng() % 150, shift = rng() % 3 * 8;
		std::vector<u32> s(count + 1), a(count + 1, 7), b(count + 1, 7);
		std::vector<uint16_t> s2(count + 1), a2(count + 1, 7), b2(count + 1, 7);
		for (u32 i = 0; i < count; i++) { s[i] = __builtin_bswap32(rng() >> shift); s2[i] = __builtin_bswap16(rng() >> (shift + 8)); }
		const u32 r = count && rng() % 2 ? __builtin_bswap32(s[rng() % count]) : u32(-1);
		const uint16_t r2 = count && rng() % 2 ? __builtin_bswap16(s2[rng() % count]) : uint16_t(-1);

		CHECK(indices_plain<u32>(a.data(), s.data(), count, r, false) == f14::copy_indices_u32<false>(b.data(), s.data(), count, r) && a == b);
		CHECK(indices_plain<u32>(a.data(), s.data(), count, r, true) == f14::copy_indices_u32<true>(b.data(), s.data(), count, r) && a == b);
		CHECK(indices_plain<uint16_t>(a2.data(), s2.data(), count, r2, false) == f14::copy_indices_u16<false>(b2.data(), s2.data(), count, r2) && a2 == b2);
		CHECK(indices_plain<uint16_t>(a2.data(), s2.data(), count, r2, true) == f14::copy_indices_u16<true>(b2.data(), s2.data(), count, r2) && a2 == b2);

		indices_plain<u32>(a.data(), s.data(), count, 0, false);
		f14::copy_swap_u32<false>(b.data(), s.data(), count);
		CHECK(a == b);
		CHECK(!f14::copy_swap_u32<true>(b.data(), s.data(), count));
		if (count) { b[rng() % count] ^= 1u << rng() % 32; CHECK(f14::copy_swap_u32<true>(b.data(), s.data(), count) && a == b); }
		if (bad > 20) break;
	}

	std::vector<uint16_t> s(601), d(601);
	uint64_t sum = 0;
	std::printf("600 indices: plain %.0f ns, NEON %.0f ns\n", ns([&](int i) { s[0] = i; sum += indices_plain<uint16_t>(d.data(), s.data(), 600, 0, false); }),
		ns([&](int i) { s[0] = i; sum += f14::copy_indices_u16<false>(d.data(), s.data(), 600, 0); }));
	std::printf("%s (%d)\n", bad ? "FAILED" : "All the same", int(sum & 1));
	return bad != 0;
}
