#pragma once
// The players' character speeds (dw5xl_player_speed.cpp), set from PC SETTINGS (GAMEPLAY) and dw5xl.ini
// (player_c1_speed, player_run_speed). 1.0 is the game's own speed. Safe from any thread.
namespace dw5xl::playerspeed {
float c1();
float run();
void setC1(float speed);    // also saved to dw5xl.ini
void setRun(float speed);
}
