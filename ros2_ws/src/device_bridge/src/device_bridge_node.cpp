// The node is header-only: every definition lives in
// device_bridge/device_bridge_node.hpp so the node-level test can construct it
// with an injected transport and link nothing but this library.
//
// This translation unit exists only to give device_bridge_node_lib a source to
// compile. The executable entry point is device_bridge_main.cpp; it owns the
// signal handling and the spin loop, and it is the only translation unit with
// a main().
#include "device_bridge/device_bridge_node.hpp"
