// SPDX-License-Identifier: GPL-2.0-only
#include "stdafx.h"
#include "f14.h"

#include "Emu/system_config.h"
#include "Emu/System.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/RSX/RSXThread.h"
#include "util/tsc.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <thread>
#include <utility>
#include <vector>

#ifdef __linux__
#include <unistd.h>
#endif

LOG_CHANNEL(f14_log, "F14");

namespace f14
{
	bool is_idle_poll_block(std::string_view spu_hash)
	{
		// Full hashes, so code of another game or game version is never affected
		return spu_hash.ends_with("85CYKKeL9h84TzxeK1r1oHQ9M5t6") // LS 0x3f450
			|| spu_hash.ends_with("57jnEmW7Hqm7wXG7TYjZH1YfiRNG"); // LS 0x3f190, reads the decrementer
	}

	void idle_poll(spu_thread* spu)
	{
		// Real work between two calls executes far more code than one turn of the polling loop
		constexpr u64 max_loop_weight = 32;
		constexpr u32 min_turns = 32;
		constexpr u64 min_spin_us = 15;

		auto& st = spu->f14_idle;

		const u64 weight = spu->block_counter - st.last_counter;
		st.last_counter = spu->block_counter;

		if (weight > max_loop_weight)
		{
			st.turns = 0;
			return;
		}

		if (st.turns++ == 0)
		{
			st.since = utils::get_tsc();
			return;
		}

		if (st.turns < min_turns)
		{
			return;
		}

		const u64 freq = utils::get_tsc_freq();
		const u64 sleep_us = g_cfg.f14.idle_sleep;

		if (!freq || !sleep_us || (utils::get_tsc() - st.since) < freq / 1'000'000 * min_spin_us)
		{
			return;
		}

		spu->state += cpu_flag::wait;

		const u64 begin = utils::get_tsc();
		std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
		st.slept += utils::get_tsc() - begin;

		if (++st.sleeps % 0x8000 == 0)
		{
			f14_log.notice("SPU 0x%x: %u idle sleeps, %u ms in total", spu->lv2_id, st.sleeps, st.slept / (freq / 1000));
		}

		static_cast<void>(spu->test_stopped());
	}

	void start_thread_monitor()
	{
#ifdef __linux__
		static bool s_started = false;

		if (std::exchange(s_started, true))
		{
			return;
		}

		std::thread([]()
		{
			std::map<std::string, u64> last;
			u64 last_flips = 0;
			auto last_time = std::chrono::steady_clock::now();
			const u64 ticks = sysconf(_SC_CLK_TCK);

			while (true)
			{
				std::this_thread::sleep_for(std::chrono::seconds(10));

				const auto now = std::chrono::steady_clock::now();
				const f64 seconds = std::chrono::duration<f64>(now - last_time).count();
				last_time = now;

				std::vector<std::pair<f64, std::string>> busy;
				std::map<std::string, u64> current;

				for (auto&& task : fs::dir("/proc/self/task"))
				{
					fs::file stat_file("/proc/self/task/" + task.name + "/stat");

					if (task.name.starts_with(".") || !stat_file)
					{
						continue;
					}

					// Files in /proc report no size
					char text[1024]{};
					stat_file.read(text, sizeof(text) - 1);
					const std::string_view line = text;
					const usz open = line.find('(');
					const usz close = line.rfind(')');

					if (open == umax || close == umax)
					{
						continue;
					}

					// utime and stime are fields 14 and 15, the state after the name is field 3
					char state = 0;
					unsigned long long utime = 0, stime = 0;

					if (std::sscanf(text + close + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &state, &utime, &stime) != 3)
					{
						continue;
					}

					const u64 total = utime + stime;
					current[task.name] = total;

					if (const auto found = last.find(task.name); found != last.end() && total > found->second)
					{
						busy.emplace_back(100. * (total - found->second) / ticks / seconds, std::string(line.substr(open + 1, close - open - 1)));
					}
				}

				last = std::move(current);
				std::sort(busy.begin(), busy.end(), std::greater<>());

				std::string out;

				for (usz i = 0; i < busy.size() && i < 16; i++)
				{
					fmt::append(out, "%s%s %.0f%%", i ? ", " : "", busy[i].second, busy[i].first);
				}

				u64 flips = last_flips;

				if (Emu.IsRunning())
				{
					if (const auto rsx = rsx::get_current_renderer())
					{
						flips = rsx->int_flip_index;
					}
				}

				f14_log.notice("%.1f FPS. Thread load (100%% = one core): %s", flips >= last_flips ? (flips - last_flips) / seconds : 0., out);
				last_flips = flips;
			}
		}).detach();
#endif
	}
}
