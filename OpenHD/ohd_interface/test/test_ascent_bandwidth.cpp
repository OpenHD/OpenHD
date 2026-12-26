#include "ascent_bandwidth.h"
#include <cassert>
int main() {
  openhd::AscentLoss loss;
  uint8_t rtp[12] = {128,96,255,255};
  loss.receive(rtp, 11, 0);
  assert(loss.sample() == -1);
  loss.receive(rtp, 12, 1);
  rtp[2] = rtp[3] = 0;
  loss.receive(rtp, 12, 2);
  loss.receive(rtp, 12, 3);
  assert(loss.sample() == 0);
  rtp[3] = 2;
  loss.receive(rtp, 12, 4);
  assert(loss.sample() == 50);
  rtp[3] = 90;
  loss.receive(rtp, 12, 2000);
  rtp[11] = 1;
  rtp[3] = 170;
  loss.receive(rtp, 12, 2001);
  assert(loss.sample() == 0);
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
  // The SDK accepts the request at startup but the AP keeps sending
  // pictures on the default 5 MHz. Retry, then settle on the working gear.
  p.result(2600,5,0);
  assert(step(4200,true,true,10,2)==-1);
  assert(step(7100,true,true,10,2)==5);
  p.result(7100,5,0);
  assert(step(11600,true,true,10,2)==2);
  p.result(11600,2,0);
  assert(step(13600,true,true,10,2)==-1);
  assert(step(60000,true,true,10,2)==-1);
  assert(step(71600,true,true,10,2)==5);
  p.result(71600,5,0);
  assert(step(72200,false,false,-1,-1)==-1);
  assert(step(74000,true,true,6,5)==-1);
  // A camera pause alone cannot force a manual 40 MHz link to 5 MHz.
  for (int t = 75000; t < 110000; t += 200)
    assert(step(t,true,false,10,5)==-1);
  assert(step(110000,true,true,10,2)==5);
  p.result(110000,5,0);
  assert(step(112000,true,true,10,5)==-1);
  assert(step(115000,false,false,-1,-1)==-1);
  assert(step(120000,true,true,8,2)==-1);
  assert(step(120500,true,true,8,2)==5);

  // Automatic mode starts with 20, climbs with sustained good MCS, then
  // permits a normal short 40 MHz reassociation without bouncing back.
  p.configure(1,5);
  assert(step(100,true,true,10,2)==-1);
  assert(step(600,true,true,10,2)==4);
  p.result(600,4,0);
  assert(step(2200,true,true,10,4)==-1);
  assert(step(5600,true,true,10,4)==-1);
  assert(step(10599,true,true,8,4)==-1);
  assert(step(10600,true,true,8,4)==5);
  p.result(10600,5,0);
  assert(step(11000,false,false,0,-1)==-1);
  assert(step(12000,true,false,0,2)==-1);
  assert(step(12400,true,true,3,5)==-1);
  assert(step(17000,true,true,2,5)==-1);
  assert(step(18600,true,true,3,5)==-1);
  assert(step(20100,true,true,3,5)==4);
  p.result(20100,4,0);
  assert(step(22000,true,true,8,4)==-1);
  assert(step(30000,true,true,10,4)==-1);
  assert(step(45000,true,true,10,4)==-1);
  assert(step(50100,true,true,10,4)==-1);
  assert(step(55100,true,true,10,4)==5);
  p.result(55100,5,0);
  // Long RF outage during the trial. Restore the last working width.
  assert(step(56000,false,false,-1,-1)==-1);
  assert(step(60000,false,false,-1,-1)==-1);
  assert(step(61000,true,false,1,2)==-1);
  assert(step(61500,true,true,10,2)==4);
  p.result(61500,4,0);
  assert(p.tick(65000,true,false,10,4,true)==-1);
  assert(step(66500,true,false,10,4)==-1);
  assert(step(68000,true,false,10,4)==-1);
  assert(step(77500,true,true,9,4)==-1);

  // The SDK can keep reporting link-up even if no traffic returns.
  p.configure(0,5);
  assert(step(0,true,true,10,4)==-1);
  assert(step(500,true,true,10,4)==5);
  p.result(500,5,0);
  assert(step(5000,true,false,10,5)==4);

  for (int cap = 2; cap <= 5; ++cap) {
    p.configure(1,cap);
    assert(step(0,true,false,0,2)==-1);
    assert(step(500,true,true,10,2)==std::min(4,cap));
    p.result(500,std::min(4,cap),0);
    for (int t = 1000; t <= 30000; t += 200) {
      int gear = step(t,true,true,10,std::min(4,cap));
      assert(gear == -1 || (gear >= 2 && gear <= cap));
      if (gear != -1) p.result(t,gear,0);
    }
  }
  p.configure(-1,5);
  assert(step(50000,true,true,10,4)==-1);
  assert(step(60000,true,true,10,4)==-1);
}
