#pragma once

#include <cstdint>

// ECS phase 9 (9h-2): a Scene object's identity for caches and stamps that used its address. Each Scene gets the next value of a
// process-wide counter when constructed; the counter only increases, so an identity never repeats within a process (an address
// can, once freed). 0 means none.
using SceneIdentity = std::uint64_t;
