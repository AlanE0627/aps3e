// SPDX-License-Identifier: GPL-2.0-only
#include "stdafx.h"
#include "f14.h"

#include "Emu/system_config.h"
#include "Emu/System.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/Memory/vm_reservation.h"
#include "util/tsc.hpp"
#include "util/asm.hpp"

#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#ifdef __linux__
#include <unistd.h>
#include <sys/resource.h>
#endif

#ifdef __ANDROID__
#include <dlfcn.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#include <atomic>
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

	namespace
	{
		constexpr u32 crowd_header = 10; // "CRWD", u8 version[2], le u32 count
		constexpr u32 crowd_record = 42;

		u32 be(const u8* p)
		{
			return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3];
		}

		void put_be(u8* p, u32 v)
		{
			p[0] = static_cast<u8>(v >> 24);
			p[1] = static_cast<u8>(v >> 16);
			p[2] = static_cast<u8>(v >> 8);
			p[3] = static_cast<u8>(v);
		}

		// EA "chunkzip" version 2: 40 byte header, then chunks whose data starts at a multiple of the alignment
		bool unpack(const std::vector<u8>& in, std::vector<u8>& out, u32& chunk_size)
		{
			if (in.size() < 40 || std::memcmp(in.data(), "chunkzip", 8) || be(&in[8]) != 2)
			{
				return false;
			}

			const u32 total = be(&in[12]);
			const u32 count = be(&in[20]);
			const u32 align = be(&in[24]);
			chunk_size = be(&in[16]);

			if (total > 0x2000000 || !chunk_size || count > 1024 || align != 16)
			{
				return false;
			}

			out.resize(total);
			usz pos = 40;
			usz done = 0;

			for (u32 i = 0; i < count; i++)
			{
				pos = utils::align<usz>(pos + 8, align) - 8;

				if (pos + 8 > in.size())
				{
					return false;
				}

				const u32 size = be(&in[pos]);
				const u32 type = be(&in[pos + 4]);
				pos += 8;

				if (type != 1 || size > in.size() - pos)
				{
					return false;
				}

				z_stream zs{};
				if (inflateInit2(&zs, -15) != Z_OK)
				{
					return false;
				}

				zs.next_in = const_cast<Bytef*>(in.data() + pos);
				zs.avail_in = size;
				zs.next_out = out.data() + done;
				zs.avail_out = static_cast<uInt>(total - done);
				const int res = inflate(&zs, Z_FINISH);
				done += zs.total_out;
				inflateEnd(&zs);

				if (res != Z_STREAM_END)
				{
					return false;
				}

				pos += size;
			}

			return done == total;
		}

		bool pack(const std::vector<u8>& in, std::vector<u8>& out, u32 chunk_size)
		{
			const u32 count = static_cast<u32>((in.size() + chunk_size - 1) / chunk_size);

			out.assign(40, 0);
			std::memcpy(out.data(), "chunkzip", 8);
			put_be(&out[8], 2);
			put_be(&out[12], static_cast<u32>(in.size()));
			put_be(&out[16], chunk_size);
			put_be(&out[20], count);
			put_be(&out[24], 16);

			for (u32 i = 0; i < count; i++)
			{
				const usz from = usz{i} * chunk_size;
				const usz len = std::min<usz>(chunk_size, in.size() - from);
				const usz head = utils::align<usz>(out.size() + 8, 16) - 8;

				z_stream zs{};
				if (deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, -15, 9, Z_DEFAULT_STRATEGY) != Z_OK)
				{
					return false;
				}

				out.resize(head + 8 + deflateBound(&zs, static_cast<uLong>(len)));
				zs.next_in = const_cast<Bytef*>(in.data() + from);
				zs.avail_in = static_cast<uInt>(len);
				zs.next_out = out.data() + head + 8;
				zs.avail_out = static_cast<uInt>(out.size() - head - 8);
				const int res = deflate(&zs, Z_FINISH);
				const u32 size = static_cast<u32>(zs.total_out);
				deflateEnd(&zs);

				if (res != Z_STREAM_END)
				{
					return false;
				}

				out.resize(head + 8 + size);
				put_be(&out[head], size);
				put_be(&out[head + 4], 1);
			}

			return true;
		}

		// Keeps `percent` of the spectators, spread evenly. Returns false if the data is not understood
		bool thin_out(std::vector<u8>& data, u32 percent)
		{
			std::vector<u8> raw;
			u32 chunk_size = 0;

			if (!unpack(data, raw, chunk_size) || raw.size() < crowd_header || std::memcmp(raw.data(), "CRWD", 4))
			{
				return false;
			}

			const u32 count = raw[6] | raw[7] << 8 | raw[8] << 16 | u32{raw[9]} << 24;

			if (raw.size() != crowd_header + u64{count} * crowd_record)
			{
				return false;
			}

			std::vector<u8> kept(raw.begin(), raw.begin() + crowd_header);
			u32 left = 0;

			for (u32 i = 0; i < count; i++)
			{
				if (u64{i + 1} * percent / 100 != u64{i} * percent / 100)
				{
					const auto rec = raw.begin() + crowd_header + usz{i} * crowd_record;
					kept.insert(kept.end(), rec, rec + crowd_record);
					left++;
				}
			}

			for (u32 i = 0; i < 4; i++)
			{
				kept[6 + i] = static_cast<u8>(left >> (i * 8));
			}

			std::vector<u8> packed;

			if (!pack(kept, packed, chunk_size) || packed.size() > data.size())
			{
				return false;
			}

			// The archive directory still holds the old size
			packed.resize(data.size());
			data = std::move(packed);
			f14_log.notice("Crowd: %u of %u spectators kept", left, count);
			return true;
		}

		class crowd_file final : public fs::file_base
		{
			struct entry
			{
				u64 size = 0;
				bool ready = false;
				std::vector<u8> data; // Empty if the original is to be used
			};

			fs::file m_file;
			std::map<u64, entry> m_entries; // By archive offset
			u32 m_percent;
			u64 m_pos = 0;

		public:
			crowd_file(fs::file&& file, std::map<u64, u64>&& entries, u32 percent)
				: m_file(std::move(file))
				, m_percent(percent)
			{
				for (const auto& [offset, size] : entries)
				{
					m_entries[offset].size = size;
				}
			}

			fs::stat_t get_stat() override
			{
				return m_file.get_stat();
			}

			fs::file_id get_id() override
			{
				return m_file.get_id();
			}

			bool trunc(u64) override
			{
				return false;
			}

			u64 write(const void*, u64) override
			{
				return 0;
			}

			u64 size() override
			{
				return m_file.size();
			}

			u64 seek(s64 offset, fs::seek_mode whence) override
			{
				const s64 pos =
					whence == fs::seek_set ? offset :
					whence == fs::seek_cur ? offset + static_cast<s64>(m_pos) :
					offset + static_cast<s64>(size());

				if (pos < 0)
				{
					fs::g_tls_error = fs::error::inval;
					return umax;
				}

				return m_pos = pos;
			}

			u64 read(void* buffer, u64 size) override
			{
				const u64 result = read_at(m_pos, buffer, size);
				m_pos += result;
				return result;
			}

			u64 read_at(u64 offset, void* buffer, u64 size) override
			{
				const u64 result = m_file.read_at(offset, buffer, size);

				auto it = m_entries.upper_bound(offset);

				if (it != m_entries.begin())
				{
					it--;
				}

				for (; it != m_entries.end() && it->first < offset + result; it++)
				{
					auto& [start, e] = *it;

					if (start + e.size <= offset)
					{
						continue;
					}

					if (!e.ready)
					{
						e.ready = true;
						e.data.resize(e.size);

						if (m_file.read_at(start, e.data.data(), e.size) != e.size || !thin_out(e.data, m_percent))
						{
							f14_log.error("Crowd data at 0x%x left unchanged", start);
							e.data = {};
						}
					}

					if (e.data.empty())
					{
						continue;
					}

					const u64 from = std::max(start, offset);
					const u64 to = std::min(start + e.size, offset + result);
					std::memcpy(static_cast<u8*>(buffer) + (from - offset), e.data.data() + (from - start), to - from);
				}

				return result;
			}
		};
	}

	fs::file wrap_archive(fs::file file, std::string_view path)
	{
		const u32 percent = static_cast<u32>(g_cfg.f14.crowd_density.get());
		constexpr std::string_view name = "/data3.big";

		if (!file || percent >= 100 || path.size() < name.size())
		{
			return file;
		}

		const std::string_view tail = path.substr(path.size() - name.size());

		if (!std::equal(tail.begin(), tail.end(), name.begin(), [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; }))
		{
			return file;
		}

		u8 head[16]{};

		if (file.read_at(0, head, sizeof(head)) != sizeof(head) || std::memcmp(head, "BIG4", 4))
		{
			return file;
		}

		const u32 count = be(head + 8);
		const u32 dir_size = be(head + 12);

		if (dir_size > 0x1000000 || dir_size <= 16)
		{
			return file;
		}

		std::vector<u8> dir(dir_size);

		if (file.read_at(0, dir.data(), dir_size) != dir_size)
		{
			return file;
		}

		std::map<u64, u64> found;
		usz pos = 16;

		for (u32 i = 0; i < count && pos + 9 <= dir.size(); i++)
		{
			const u32 offset = be(&dir[pos]);
			const u32 size = be(&dir[pos + 4]);
			const auto first = dir.begin() + pos + 8;
			const auto last = std::find(first, dir.end(), 0);
			const std::string_view entry_name(reinterpret_cast<const char*>(&*first), last - first);

			if (entry_name.starts_with("data/sceneassets/crowdplacement/crowd_") && size < 0x1000000)
			{
				found.emplace(offset, size);
			}

			pos = (last - dir.begin()) + 1;
		}

		if (found.empty())
		{
			return file;
		}

		f14_log.notice("Crowd density %u%%: %u placement files", percent, found.size());

		fs::file result;
		result.reset(std::make_unique<crowd_file>(std::move(file), std::move(found), percent));
		return result;
	}

#ifdef __ANDROID__
	namespace
	{
		constexpr int nice_rsx = -10;
		constexpr int nice_ppu = -8;
		constexpr usz max_hint_ppu = 4;

		struct important_thread
		{
			int tid;
			bool is_rsx;
			u64 ticks;
		};

		std::mutex s_important_mutex;
		std::vector<important_thread> s_important;

		// CPU time used by a thread, or umax if it does not exist anymore
		u64 thread_ticks(int tid)
		{
			char path[64]{};
			std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);

			std::FILE* f = std::fopen(path, "re");

			if (!f)
			{
				return umax;
			}

			char text[1024]{};
			const usz size = std::fread(text, 1, sizeof(text) - 1, f);
			std::fclose(f);

			const usz close = std::string_view(text, size).rfind(')');
			unsigned long long utime = 0, stime = 0;

			if (close == umax || std::sscanf(text + close + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) != 2)
			{
				return umax;
			}

			return utime + stime;
		}

		// Android's performance hint API (Android 13, changing threads needs 14), looked up at run time
		struct hint_api
		{
			void* (*get_manager)() = nullptr;
			void* (*create)(void*, const s32*, size_t, s64) = nullptr;
			int (*report)(void*, s64) = nullptr;
			void (*close)(void*) = nullptr;

			hint_api()
			{
				if (void* lib = ::dlopen("libandroid.so", RTLD_NOW))
				{
					get_manager = reinterpret_cast<decltype(get_manager)>(::dlsym(lib, "APerformanceHint_getManager"));
					create = reinterpret_cast<decltype(create)>(::dlsym(lib, "APerformanceHint_createSession"));
					report = reinterpret_cast<decltype(report)>(::dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
					close = reinterpret_cast<decltype(close)>(::dlsym(lib, "APerformanceHint_closeSession"));
				}
			}

			bool usable() const
			{
				return get_manager && create && report && close;
			}
		};
	}
#endif

	void add_important_thread([[maybe_unused]] bool is_rsx)
	{
#ifdef __ANDROID__
		if (!g_cfg.f14.phone_boost)
		{
			return;
		}

		std::lock_guard lock(s_important_mutex);
		s_important.push_back({::gettid(), is_rsx, 0});
#endif
	}

#ifdef __ANDROID__
	namespace
	{
		// Where the RSX thread spends its time. Only while the log is on
		std::atomic<bool> s_profile_rsx{false};
		std::atomic<u32> s_sample_count{0};
		std::atomic<u64> s_samples[0x4000]{};

		void on_profile_signal(int, siginfo_t*, void* context)
		{
			const u64 pc = static_cast<const ucontext_t*>(context)->uc_mcontext.pc;
			s_samples[s_sample_count.fetch_add(1, std::memory_order_relaxed) % std::size(s_samples)].store(pc, std::memory_order_relaxed);
		}

		// Called by the RSX thread
		void start_rsx_profile()
		{
			struct sigaction action{};
			action.sa_sigaction = on_profile_signal;
			action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
			sigemptyset(&action.sa_mask);

			struct sigevent event{};
			event.sigev_notify = SIGEV_THREAD_ID;
			event.sigev_signo = SIGPROF;
			event.sigev_notify_thread_id = ::gettid();

			timer_t timer{};
			const itimerspec interval{{0, 5'000'000}, {0, 5'000'000}};

			if (::sigaction(SIGPROF, &action, nullptr) || ::timer_create(CLOCK_THREAD_CPUTIME_ID, &event, &timer) || ::timer_settime(timer, 0, &interval, nullptr))
			{
				f14_log.error("Cannot profile the RSX thread (%d)", errno);
			}
		}

		void print_rsx_profile()
		{
			const u32 count = std::min<u32>(s_sample_count.exchange(0), ::size32(s_samples));
			std::map<std::string, u32> places;

			for (u32 i = 0; i < count; i++)
			{
				const u64 pc = s_samples[i].load(std::memory_order_relaxed);
				Dl_info info{};
				std::string place = "generated code";

				if (::dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_fname)
				{
					const std::string_view path = info.dli_fname;
					place = fmt::format("%s+%x", path.substr(path.rfind('/') + 1), (pc - reinterpret_cast<u64>(info.dli_fbase)) & -64);
				}

				places[place]++;
			}

			std::vector<std::pair<u32, std::string>> sorted;

			for (const auto& [place, hits] : places)
			{
				sorted.emplace_back(hits, place);
			}

			std::sort(sorted.begin(), sorted.end(), std::greater<>());

			std::string out;

			for (usz i = 0; i < sorted.size() && i < 250; i++)
			{
				fmt::append(out, " %s:%u", sorted[i].second, sorted[i].first);
			}

			if (count)
			{
				f14_log.notice("RSX profile, %u samples:%s", count, out);
			}
		}
	}
#endif

	void on_frame()
	{
#ifdef __ANDROID__
		if (s_profile_rsx.exchange(false))
		{
			start_rsx_profile();
		}

		if (!g_cfg.f14.phone_boost)
		{
			return;
		}

		// Only used by the RSX thread
		static const hint_api api;
		static void* session = nullptr;
		static std::vector<s32> session_tids;
		static std::chrono::steady_clock::time_point last_frame{};
		static std::chrono::steady_clock::time_point next_refresh{};
		static bool reported_failure = false;

		constexpr s64 target_ns = 16'600'000;

		const auto now = std::chrono::steady_clock::now();
		const s64 frame_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_frame).count();
		last_frame = now;

		if (now >= next_refresh)
		{
			next_refresh = now + std::chrono::seconds(5);

			std::vector<std::pair<u64, int>> ppu;
			std::vector<s32> tids;
			{
				std::lock_guard lock(s_important_mutex);

				for (auto it = s_important.begin(); it != s_important.end();)
				{
					const u64 ticks = thread_ticks(it->tid);

					if (ticks == umax)
					{
						it = s_important.erase(it);
						continue;
					}

					// Done again every time, other code resets the priority after compiling
					::setpriority(PRIO_PROCESS, it->tid, it->is_rsx ? nice_rsx : nice_ppu);

					if (it->is_rsx)
					{
						tids.push_back(it->tid);
					}
					else if (ticks > it->ticks)
					{
						ppu.emplace_back(ticks - it->ticks, it->tid);
					}

					it->ticks = ticks;
					it++;
				}
			}

			std::sort(ppu.begin(), ppu.end(), std::greater<>());

			for (usz i = 0; i < ppu.size() && i < max_hint_ppu; i++)
			{
				tids.push_back(ppu[i].second);
			}

			std::sort(tids.begin(), tids.end());

			if (api.usable() && !tids.empty() && (!session || tids != session_tids))
			{
				if (session)
				{
					api.close(session);
					session = nullptr;
				}

				if (void* manager = api.get_manager())
				{
					session = api.create(manager, tids.data(), tids.size(), target_ns);
				}

				if (session)
				{
					f14_log.notice("Performance hints for %u threads", tids.size());
				}

				session_tids = std::move(tids);
			}

			if (!session && !std::exchange(reported_failure, true))
			{
				f14_log.warning("Performance hints are not available on this phone");
			}
		}

		// Pauses and loading are not late frames
		if (session && frame_ns > 0 && frame_ns < 250'000'000)
		{
			// The menus run at 20 FPS because the game waits, not because the phone is slow. With the frame time alone
			// Android would raise the clock all the time and heat the phone. Do not report more than the threads worked
			static s64 last_cpu_ns = 0;
			static const void* last_session = nullptr;
			s64 cpu_ns = 0;

			for (s32 tid : session_tids)
			{
				// Same as pthread_getcpuclockid
				timespec ts{};

				if (::clock_gettime(static_cast<clockid_t>((~static_cast<u32>(tid) << 3) | 6), &ts) == 0)
				{
					cpu_ns += ts.tv_sec * 1'000'000'000ll + ts.tv_nsec;
				}
			}

			const s64 worked_ns = cpu_ns - std::exchange(last_cpu_ns, cpu_ns);

			if (std::exchange(last_session, session) == session && worked_ns > 0)
			{
				api.report(session, std::min(frame_ns, worked_ns));
			}
		}
#endif
	}

	void start_thread_monitor()
	{
#ifdef __linux__
		static bool s_started = false;

		if (std::exchange(s_started, true))
		{
			return;
		}

#ifdef __ANDROID__
		s_profile_rsx = true;
#endif

		std::thread([]()
		{
			[[maybe_unused]] u32 rounds = 0;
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

#ifdef __ANDROID__
				if (++rounds % 6 == 0)
				{
					print_rsx_profile();
				}
#endif
			}
		}).detach();
#endif
	}
}
