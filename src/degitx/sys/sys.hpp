#pragma once

// degitx::sys: the operating system, portably. See the individual headers:
//   error.hpp            last_os_error()
//   file.hpp             File, read_file, write_file, write_file_atomic, copy_file, rename_file,
//                        remove_file, remove_all, create_directories, file_info, exists,
//                        list_directory, list_files
//   mapped_file.hpp      MappedFile (read-only)
//   dynamic_library.hpp  DynamicLibrary
//   paths.hpp            join_path, parent_path, file_name, app_dir, temp_dir
//   environment.hpp      get_env
//   random.hpp           secure_random, secure_random_u64 (OS CSPRNG)
//   cpu.hpp              cpu_info: features, cores, caches
//   memory.hpp           memory_info, process_memory
//   process.hpp          process_id, executable_path, host_name, os_description
//   thread.hpp           thread name, id, priority, affinity, current_cpu

#include <degitx/sys/cpu.hpp>
#include <degitx/sys/dynamic_library.hpp>
#include <degitx/sys/environment.hpp>
#include <degitx/sys/error.hpp>
#include <degitx/sys/file.hpp>
#include <degitx/sys/mapped_file.hpp>
#include <degitx/sys/memory.hpp>
#include <degitx/sys/paths.hpp>
#include <degitx/sys/process.hpp>
#include <degitx/sys/random.hpp>
#include <degitx/sys/thread.hpp>
