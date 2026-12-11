# Measuring power draw for Xilinx devices

Header-only library that samples the power of an AMD Xilinx Alveo U280 or VCK5000 from sysfs while a kernel runs: total card power, and where the card exposes them, the FPGA core supply (programmable logic) and temperatures.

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

## Several rails: card total, programmable logic, temperatures

`measureFpgaPower` returns total card power only. To separate the FPGA's programmable logic
from the rest of the card, and to watch temperature (leakage rises with it), sample all rails
together:

```cpp
vitis_power::Sensors sensors = vitis_power::U280::sensors();   // or VCK5000::sensors()
// sensors.names(): e.g. card_w vccint_w fpga_temp_c ...  (only the rails that read)

std::atomic<bool> stop{false};
vitis_power::Profile profile;
std::thread t([&] { profile = vitis_power::measure(sensors, stop); });
execute_on_device(...); wait_for_kernels(...);
stop = true;
t.join();

double card   = profile.mean("card_w");      // NaN if the card has no such rail
double pl     = profile.mean("vccint_w");
double t_end  = profile.last("fpga_temp_c");
vitis_power::writeProfile("trace.csv", profile, "bench");          // phase,time_s,<channels>
```

| Channel | U280 (XMC sysfs) | VCK5000 (hwmon) |
|---|---|---|
| `card_w` (required) | 12V PCIe + 12V aux | 12V PCIe + 12V aux 0 + 12V aux 1 |
| `vccint_w` | `xmc_vccint_vol` × `xmc_vccint_curr` | `in5_input` × `curr4_input` |
| `pex_3v3_w` | `xmc_3v3_pex_vol` × `xmc_3v3_pex_curr` | |
| `fpga_temp_c` | `xmc_fpga_temp` | |
| `hbm_temp_c` | `xmc_hbm_temp` | |
| `hwmon_temp1_c` | | `temp1_input` / 1000 |

`vccint_w` is the FPGA core supply (VCCINT): the programmable logic without HBM, transceivers
or the board. `card_w` keeps its old definition (12V inputs only), so results stay comparable.
Optional channels are used only if their files read when `sensors()` is called; whether a
rail is exposed (and reads non-zero) depends on card, firmware and driver, so check
`sensors.names()` and compare with `xbutil examine -d <bdf> -r electrical`.

Other rails can be added without code changes, with paths relative to the sensor directory:
`VITIS_POWER_EXTRA="name_w=vol_file*curr_file*1e-6;other=file"` (terms joined with `+`,
factors with `*`, a number is a scale).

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
