#pragma once
#include "l3.h"
struct Pyr { Plane l[4]; };                       // l[3] = full-res guide, l[2] .. l[0] coarser
struct LevelOut { std::vector<V2> prior, bm, lk; int tw = 0, th = 0; };
struct Timing { double prep = 0, lvl[4] = {0, 0, 0, 0}, fillms = 0; };
void buildPyr(const uint16_t* raw, int w, int h, const float black[4], float white, int threads, Pyr& out);
void refTilesAll(const Pyr& ref, float alpha, float beta, Tiles out[4]);
void alignFull(const Pyr& ref, const Pyr& mov, const Tiles tiles[4], const Cfg& cfg, int threads, LevelOut out[4], Timing* tm);
