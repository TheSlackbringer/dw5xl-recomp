#pragma once
// Issue 040: one of the game's functions, called from our own code and run to its end.
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

namespace dw5xl {
// Translated code stops wherever it is when the scheduler has something due (a field, a timer), and the scheduler goes on
// with it from ctx->pc. After a plain call from our code the function may so be half done, with leftovers in its result
// registers. This goes on with it until it has returned: to the caller's address, with the caller's stack. What is due
// waits that long, so only for functions that never wait themselves.
inline void runGameFunction(PS2Runtime::RecompiledFunction function, uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t back = getRegU32(ctx, 31), stack = getRegU32(ctx, 29);
    function(ram, ctx, runtime);
    while ((ctx->pc != back || getRegU32(ctx, 29) != stack) && runtime->hasFunction(ctx->pc))
        runtime->lookupFunction(ctx->pc)(ram, ctx, runtime);
}
} // namespace dw5xl
