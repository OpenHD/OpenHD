#include "ascent_bandwidth.h"
#include <cassert>
int main() {
  openhd::AscentBandwidth p;
  auto step = [&](int t, bool up, bool video, int mcs, int width) {
    return p.tick(t, up, video, mcs, width);
  };
  p.configure(0,5);
  assert(step(0,false,false,-1,2)==-1);
  assert(step(100,true,false,-1,2)==-1);
  assert(step(600,true,true,6,2)==5);
  p.result(600,5,-7);
  assert(step(1200,true,true,8,2)==-1);
  assert(step(2600,true,true,8,2)==5);
  p.configure(1,5);
  assert(step(2700,true,true,8,2)==-1);
  assert(step(3200,true,true,8,2)==3);
  p.result(3200,3,0);
  assert(step(5000,true,true,8,3)==-1);
  assert(step(8300,true,true,8,3)==-1);
  assert(step(13300,true,true,8,3)==4);
  p.result(13300,4,0);
  assert(step(15600,true,true,8,4)==-1);
  assert(step(18500,true,true,8,4)==-1);
  assert(step(23500,true,true,8,4)==5);
  p.result(23500,5,0);
  assert(step(24000,false,false,0,2)==-1);
  assert(step(25500,true,false,8,5)==-1);
  assert(step(28000,true,false,8,5)==4);
  p.result(28000,4,0);
  assert(step(30700,true,true,10,4)==-1);
  assert(step(35500,true,true,10,4)==-1);
  assert(step(36500,false,false,-1,2)==-1);
  assert(step(37500,true,true,10,2)==-1);
  assert(step(38000,true,true,10,2)==4);
  p.result(38000,4,0);
  assert(step(41000,true,true,10,4)==-1);
  assert(step(44000,true,true,2,4)==-1);
  assert(step(45500,true,true,2,4)==3);
  p.result(45500,3,0);
  assert(step(50200,true,false,8,3)==2);
  p.result(50200,2,0);
  assert(step(55000,true,false,8,2)==-1);
  assert(step(65000,true,false,8,2)==2);
  p.configure(0,4);
  assert(step(70000,true,true,10,2)==-1);
  assert(step(70500,true,true,10,2)==4);
  p.result(70500,4,0);
  assert(step(73000,true,true,10,4)==-1);
  assert(step(78000,true,true,10,4)==-1);
  assert(step(84000,true,true,10,4)==-1);
  p.configure(-1,5);
  assert(step(50000,true,true,10,4)==-1);
  assert(step(60000,true,true,10,4)==-1);
}
