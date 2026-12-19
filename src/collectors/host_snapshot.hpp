#pragma once

#include "gpu_cpu.hpp"
#ifndef PROC_NET_NO_MAIN
#define PROC_NET_NO_MAIN 1
#endif
#ifndef PROC_NET_NO_IMPL
#define PROC_NET_NO_IMPL 1
#endif
#include "proc_net.cpp"

#include <string>

namespace lswtm {

std::string host_snapshot_json(double interval_seconds);

}
