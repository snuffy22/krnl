#include "user/btop/telemetry.hpp"
#include <cassert>

int main() {
    using namespace telemetry;
    assert(model("model name : Intel(R) Core(TM) i5-2500K CPU @ 3.30GHz\n") == "Intel Core i5-2500K");
    assert(model("") == "krnl");
    assert(driver_mhz("cpu0 _PSS speed=1600\ncpu1 _PSS speed=2100\ncpu2 speed=bad") == 1850);
    assert(driver_mhz("cpu0 _PSS nominal=3301") == 0);
    std::vector<Counters> start{{10, 20, 30}, {10, 20, 30}};
    std::vector<Counters> end{{2010, 1020, 3030}, {3010, 3020, 3030}};
    assert(clock_mhz(start, end, 1) == 3750);
    assert(clock_mhz(start, start, 1) == 0);
    assert(clock_mhz({}, end, 1) == 0);
    assert(clock_mhz(start, end, 0) == 0);

    Energy power;
    assert(!power.sample("package=0 shift=1 e_package=4294967294\npackage=1 shift=2 e_package=8", 0));
    assert(power.sample("package=1 shift=2 e_package=12\npackage=0 shift=1 e_package=2", 500000) == 6);
    assert(!power.sample("package=0 shift=1 e_package=10", 500000));
    assert(!power.sample("", 500000));

    Temperatures intel(
        "chip=intel-temp bus=isa addr=0x00 ch=temp1 type=temp value=37000 unit=mC label=Package id 0\n"
        "chip=intel-temp bus=isa addr=0x01 ch=temp2 type=temp value=31500 unit=mC label=Core 0\n"
        "chip=intel-temp bus=isa addr=0x00 ch=temp3 type=temp value=fault label=Core 1");
    assert(intel.total() == 37 && intel.cores.size() == 1 && intel.cores.at(1ULL << 32) == 32);
    Temperatures amd(
        "chip=amd-temp bus=pci addr=0x00 ch=temp1 type=temp value=65000 unit=mC label=Tctl\n"
        "chip=amd-temp bus=pci addr=0x00 ch=temp2 type=temp value=45000 unit=mC label=Tdie");
    assert(amd.total() == 45);
    assert(Temperatures("").total() == -1);
}
