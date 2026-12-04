# Measuring power draw for Xilinx devices

Header-only library that samples the total card power of an AMD Xilinx Alveo U280 or VCK5000 from sysfs while a kernel runs.

- `#include "vitis-power.hpp"` (C++17)
- Sample power on a separate thread until a `std::atomic<bool>` stop flag is set (see Host code below)
- Set `isWriteToFile=true` to write the power profile (`time_s,power_w`) to `power_profile_u280.txt` or `power_profile_vck5000.txt`
- At least one sample is always taken; the returned value is the mean over all samples
- The pause between samples defaults to 1 ms (`vitis_power::DEFAULT_SAMPLE_INTERVAL`) and can be passed as a third argument

## Host code

```cpp
#include <atomic>
#include <thread>
#include "vitis-power.hpp"

double cardPowerAvgInWatt = 0.0;
std::atomic<bool> stop_measurement{false};

std::thread power_thread([&]() {
  bool write_profile = true;
  cardPowerAvgInWatt = vitis_power::U280::measureFpgaPower(stop_measurement, write_profile);
});

execute_on_device(...);                       // enqueue kernels
cl::Event::waitForEvents(kernelEvents);       // wait until they have finished
stop_measurement = true;
power_thread.join();

printf("Avg Card Power: %f W\n", cardPowerAvgInWatt);
```

Stop the measurement only after the kernels have *completed*: `enqueueTask()` returns immediately.

The older `measureFpgaPower(bool &stop, ...)` overload still exists but is deprecated. If you use it, write the flag with `__atomic_store_n(&flag, true, __ATOMIC_SEQ_CST)`.

## Finding the sensors

The sensor directory is found automatically: the library searches `/sys/bus/pci/devices/` for the card's sensor files and keeps only Xilinx devices (PCI vendor `0x10ee`). If no card or more than one card is found, it throws `std::runtime_error`; then set the directory explicitly:

| Card | Environment variable | Example |
|---|---|---|
| U280 | `VITIS_POWER_U280_SYSFS` | `/sys/bus/pci/devices/0000:c3:00.1/xmc.u.19922944/` |
| VCK5000 | `VITIS_POWER_VCK5000_HWMON` | `/sys/bus/pci/devices/0000:27:00.1/hwmon/hwmon7/` |

`vitis_power::U280::sensorDir()` / `vitis_power::VCK5000::sensorDir()` return the directory that will be used, so you can check it before starting a measurement.

## U280

Card power = 12V PCIe slot (`xmc_12v_pex_vol` × `xmc_12v_pex_curr`) + 12V auxiliary (`xmc_12v_aux_vol` × `xmc_12v_aux_curr`).

`cardPowerAvgInWatt = vitis_power::U280::measureFpgaPower(stop_measurement, write_profile);`

## VCK5000

Card power = 12V PCIe slot (`in0_input` × `curr1_input`) + 12V aux 0 (`in3_input` × `curr2_input`) + 12V aux 1 (`in4_input` × `curr3_input`). Check the hwmon mapping on your system with `xbutil examine -d <bdf> -r electrical`.

`cardPowerAvgInWatt = vitis_power::VCK5000::measureFpgaPower(stop_measurement, write_profile);`
