#include "reality/reality.hpp"
#include <cassert>
using namespace reality;
int main() {
  PerceptionEngine pe(8);
  SourceConfig s; s.id="owned"; s.sensorId="owned"; s.name="enrollment-original";
  s.kind="sensor"; s.origin="mqtt"; s.region={0,1}; s.ttlMs=10;
  s.lastUpdated=now_ms()-1000; s.lastValue={0.5}; pe.add_source(s);
  pe.update_from_perceptual_space({0.5,0,0.75,0.375,0,0,0,0}); pe.globalStep=37;
  auto actual=to_json(*pe.get_source("owned")); Json::Object expected;
  for (auto key : {"id","sensorId","name","type","origin","ttlMs","region","lastUpdated","lastValue"}) expected[key]=actual.at(key);
  auto wrong=expected; wrong["name"]="replaced";
  assert(!pe.reconcile_expired_source("owned",wrong));
  assert(pe.reconcile_expired_source("owned",expected));
  assert(pe.globalStep==37); assert(pe.assemble_vector()[0]==0);
  // A late in-flight RE response cannot restore the retired observation.
  pe.update_from_perceptual_space({0.5,0,0.75,0.375,0,0,0,0});
  assert(pe.assemble_vector()[0]==0); assert(pe.assemble_vector()[2]==0.75);
  assert(pe.assemble_vector()[3]==0.375);
  assert(pe.update_sensor_value("owned",{0.625}));
  assert(pe.assemble_vector()[0]==0.625);
  assert(!pe.reconcile_expired_source("owned",expected));
  return 0;
}
