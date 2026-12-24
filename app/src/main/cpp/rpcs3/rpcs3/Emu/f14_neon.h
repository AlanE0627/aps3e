#pragma once

// NEON versions of conversions that RPCS3 has only for x86. No other includes, so that .github/f14_test.cpp can check them
#include <arm_neon.h>
#include <cstdint>

namespace f14
{
	// Copies big endian words. Returns whether dst was different, if Compare is set
	template <bool Compare>
	inline bool copy_swap_u32(uint32_t* dst, const uint32_t* src, uint32_t count)
	{
		const auto swap = [](uint32x4_t v) { return vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(v))); };

		uint32x4_t diff = vdupq_n_u32(0);
		uint32_t i = 0;

		for (; count - i >= 16; i += 16)
		{
			uint32x4x4_t v = vld1q_u32_x4(src + i);

			for (int k = 0; k < 4; k++)
			{
				v.val[k] = swap(v.val[k]);
			}

			if constexpr (Compare)
			{
				const uint32x4x4_t old = vld1q_u32_x4(dst + i);
				diff = vorrq_u32(diff, vorrq_u32(vorrq_u32(veorq_u32(v.val[0], old.val[0]), veorq_u32(v.val[1], old.val[1])),
					vorrq_u32(veorq_u32(v.val[2], old.val[2]), veorq_u32(v.val[3], old.val[3]))));
			}

			vst1q_u32_x4(dst + i, v);
		}

		uint32_t rest = 0;

		for (; i < count; i++)
		{
			const uint32_t v = __builtin_bswap32(src[i]);
			rest |= v ^ dst[i];
			dst[i] = v;
		}

		return Compare && (rest | vmaxvq_u32(diff)) != 0;
	}

	// Copies big endian indices and returns the highest (upper half) and lowest index (lower half).
	// With Restart, restart_index becomes the highest number and is not counted
	template <bool Restart>
	inline uint64_t copy_indices_u16(uint16_t* dst, const uint16_t* src, uint32_t count, uint16_t restart_index)
	{
		uint16x8_t lo = vdupq_n_u16(0xffff);
		uint16x8_t hi = vdupq_n_u16(0);
		const uint16x8_t restart = vdupq_n_u16(restart_index);
		uint32_t i = 0;

		for (; count - i >= 16; i += 16)
		{
			uint16x8x2_t v = vld1q_u16_x2(src + i);

			for (int k = 0; k < 2; k++)
			{
				uint16x8_t x = vreinterpretq_u16_u8(vrev16q_u8(vreinterpretq_u8_u16(v.val[k])));

				if constexpr (Restart)
				{
					const uint16x8_t is_restart = vceqq_u16(x, restart);
					hi = vmaxq_u16(hi, vbicq_u16(x, is_restart));
					x = vorrq_u16(x, is_restart);
				}
				else
				{
					hi = vmaxq_u16(hi, x);
				}

				lo = vminq_u16(lo, x);
				v.val[k] = x;
			}

			vst1q_u16_x2(dst + i, v);
		}

		uint16_t min = vminvq_u16(lo);
		uint16_t max = vmaxvq_u16(hi);

		for (; i < count; i++)
		{
			const uint16_t x = __builtin_bswap16(src[i]);

			if (Restart && x == restart_index)
			{
				dst[i] = 0xffff;
				continue;
			}

			min = x < min ? x : min;
			max = x > max ? x : max;
			dst[i] = x;
		}

		return uint64_t{max} << 32 | min;
	}

	template <bool Restart>
	inline uint64_t copy_indices_u32(uint32_t* dst, const uint32_t* src, uint32_t count, uint32_t restart_index)
	{
		uint32x4_t lo = vdupq_n_u32(0xffffffff);
		uint32x4_t hi = vdupq_n_u32(0);
		const uint32x4_t restart = vdupq_n_u32(restart_index);
		uint32_t i = 0;

		for (; count - i >= 8; i += 8)
		{
			uint32x4x2_t v = vld1q_u32_x2(src + i);

			for (int k = 0; k < 2; k++)
			{
				uint32x4_t x = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(v.val[k])));

				if constexpr (Restart)
				{
					const uint32x4_t is_restart = vceqq_u32(x, restart);
					hi = vmaxq_u32(hi, vbicq_u32(x, is_restart));
					x = vorrq_u32(x, is_restart);
				}
				else
				{
					hi = vmaxq_u32(hi, x);
				}

				lo = vminq_u32(lo, x);
				v.val[k] = x;
			}

			vst1q_u32_x2(dst + i, v);
		}

		uint32_t min = vminvq_u32(lo);
		uint32_t max = vmaxvq_u32(hi);

		for (; i < count; i++)
		{
			const uint32_t x = __builtin_bswap32(src[i]);

			if (Restart && x == restart_index)
			{
				dst[i] = 0xffffffff;
				continue;
			}

			min = x < min ? x : min;
			max = x > max ? x : max;
			dst[i] = x;
		}

		return uint64_t{max} << 32 | min;
	}
}
