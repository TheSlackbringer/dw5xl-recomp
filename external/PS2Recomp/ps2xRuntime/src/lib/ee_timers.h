#pragma once

class PS2Memory;

// PS2Memory puts off the work of the EE timers between checkpoints (see advanceEeTimers in ps2_memory.cpp).

// Brings memory.m_eeTimers up to date. Call it before the timers are read or changed outside advanceEeTimers.
void settleEeTimers(PS2Memory &memory) noexcept;

// Call it when the timers or the I/O registers were changed or replaced, for example by a loaded state.
void eeTimersReplaced(PS2Memory &memory) noexcept;
