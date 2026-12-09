#include "ground_ae.hpp"
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <vector>
static void require(bool value) {
  if (!value) throw std::runtime_error("Ground AE check failed");
}
int main() {
  using namespace openhd::ground_ae;
  constexpr int w=160,h=100,stride=192;
  std::vector<uint8_t> image(stride*h, 16);
  for(int y=0;y<h;y++)for(int x=0;x<w;x++)image[y*stride+x]=y<h/2?235:55;
  require(meter(image.data(),image.size(),stride,w,h,0)==55);
  require(meter(image.data(),image.size(),stride,w,h,1)==55);
  require(meter(image.data(),image.size(),stride,w,h,2)==235);
  require(meter(image.data(),image.size(),stride,w,h,8)==235);
  require(meter(image.data(),image.size(),stride,w,h,10)==55);
  require(meter(image.data(),10,stride,w,h,0)==-1);
  require(meter(image.data(),image.size(),stride,w,h,4)==-1);
  require(meter(image.data(),image.size(),stride,w,h,0,Region::Center)==145);
  require(meter(image.data(),image.size(),stride,w,h,4,Region::Center)==145);
  // Model native AE + display gamma under a bright sky. Bias raises the
  // darker ground; the sky is permitted to clip. This is an algorithm
  // simulation, not a claim about ISP convergence speed or outdoor IQ.
  Controller controller;
  int bias=8;
  for(int i=0;i<30;i++) {
    const int ground=std::lround(55*std::pow(2.,(bias-8)/8.));
    for(int y=h/2;y<h;y++)for(int x=0;x<w;x++)image[y*stride+x]=ground;
    bias=controller.update(meter(image.data(),image.size(),stride,w,h,0),bias);
  }
  require(bias>=14 && bias<=16);
  require(controller.update(-1,bias)==bias);
  controller.reset(); bias=8;
  for(int i=0;i<30;i++)
    bias=controller.update(std::lround(190*std::pow(2.,(bias-8)/8.)),bias);
  require(bias<=3);
  controller.reset();
  require(controller.update(255,0)==0);
  controller.reset();
  require(controller.update(16,16)==16);
  Exposure exposure{10, 256};
  const auto initial = fixed_rate_exposure(-1, exposure, 0);
  require(initial.shutter == 10 && initial.gain == 256);
  for (int i = 0; i < 20; ++i)
    exposure = fixed_rate_exposure(16, exposure, 0);
  require(exposure.shutter == 40 && exposure.gain == 2048);
  exposure = fixed_rate_exposure(105, exposure, 1);
  require(exposure.shutter == 20 && exposure.gain == 2048);
  for (int i = 0; i < 20; ++i)
    exposure = fixed_rate_exposure(235, exposure, 1);
  require(exposure.shutter == 1 && exposure.gain == 256);
  const auto stable = fixed_rate_exposure(105, {8, 320}, 0);
  require(stable.shutter == 8 && stable.gain == 320);

  // Model display gamma and a scene getting eight times darker and brighter.
  // The controller should find the target from an actual sequence of luma
  // samples without exceeding 4 ms or raising gain before using shutter.
  exposure = {10, 256};
  for (double light : {16.0, 2.0, 16.0}) {
    int luma = 0;
    for (int i = 0; i < 26; ++i) {
      luma = std::min(235, 16 + int(std::lround(89 * std::pow(
          light * exposure.shutter * exposure.gain / 40960., 1. / 2.2))));
      exposure = fixed_rate_exposure(luma, exposure, 0);
      require(exposure.shutter <= 40);
      require(exposure.gain == 256 || exposure.shutter == 40);
    }
    require(std::abs(luma - 105) <= 8);
  }
  std::cout << "Ground metering, orientation, synthetic sky/ground and bounded AE passed\n";
}
