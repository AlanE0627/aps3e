// SPDX-License-Identifier: GPL-2.0-only
// FIFA 14 (BLES-01876 / BLUS-31189) specific helpers
#pragma once

#include "util/types.hpp"
#include "Utilities/File.h"

#include <string>
#include <string_view>

class spu_thread;

namespace f14
{
	// True for the job manager routines the game's own SPU threads spin in while they have nothing to do
	bool is_idle_poll_block(std::string_view spu_hash);

	// Called at the entry of those routines. Puts the thread to sleep once it is clear that it only polls
	void idle_poll(spu_thread* spu);

	// Presents thinned out crowd placement data of data3.big. Returns the file unchanged for any other file
	fs::file wrap_archive(fs::file file, std::string_view path);

	// Called by every PPU thread and by the RSX thread when they start. They decide the frame rate, so the phone
	// is asked to prefer them
	void add_important_thread(bool is_rsx);

	// Called by the RSX thread for every frame. Tells Android how late the frame is, so that it raises the clocks
	void on_frame();

	// Writes the CPU time of the busiest threads and the frame rate to the log every 10 seconds
	void start_thread_monitor();
}
