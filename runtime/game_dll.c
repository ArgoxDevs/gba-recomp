/* Windows: the game's generated code as `game.dll`, for the precompiled player (game_so.c). TinyCC compiles this file, which takes in
   gen.c (-I its folder), and links it with play.def: what the player exports. Functions are imported by themselves; data must say it. */
#define RT_DATA extern __declspec(dllimport)
#define rt_entry gen_entry
#define rt_dispatch gen_dispatch
#define rt_known gen_known
#include "gba_rt.h"
__declspec(dllexport) void gen_entry(Cpu *c);
__declspec(dllexport) void gen_dispatch(Cpu *c, u32 target);
__declspec(dllexport) int gen_known(u32 target);
#include "gen.c"
