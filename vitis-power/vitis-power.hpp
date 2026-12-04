#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <glob.h>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace vitis_power {

// One power reading: seconds since the start of the measurement, card power in W
struct Sample {
    double time_s;
    double watt;
};

// Default pause between two readings. The sysfs sensors update far less often
// than this, so sampling faster only repeats values and costs a CPU core.
inline constexpr std::chrono::microseconds DEFAULT_SAMPLE_INTERVAL{1000};

namespace detail {

// Reads the first whitespace-separated value of a sysfs file.
inline double readValue(const std::string &filename) {
    std::ifstream infile(filename);
    double val;
    if (!infile || !(infile >> val)) {
        throw std::runtime_error("vitis_power: cannot read sensor file " + filename);
    }
    return val;
}

inline bool fileExists(const std::string &filename) {
    std::ifstream f(filename);
    return f.good();
}

inline std::string withTrailingSlash(std::string dir) {
    if (!dir.empty() && dir.back() != '/') dir += '/';
    return dir;
}

// True if the PCI device that contains `path` (/sys/bus/pci/devices/<bdf>/...)
// is a Xilinx/AMD device (vendor 0x10ee).
inline bool isXilinxDevice(const std::string &path) {
    const std::string prefix = "/sys/bus/pci/devices/";
    if (path.compare(0, prefix.size(), prefix) != 0) return false;
    size_t end = path.find('/', prefix.size());
    std::string vendorFile = path.substr(0, end) + "/vendor";
    std::ifstream f(vendorFile);
    std::string vendor;
    return f >> vendor && vendor == "0x10ee";
}

// Finds the sensor directory of the card:
//   1. the environment variable `envVar`, if set;
//   2. otherwise every directory matching `markerGlob` (the glob of one sensor
//      file) that belongs to a Xilinx PCI device. Exactly one match is required;
//      with several cards installed, set the environment variable.
inline std::string resolveSensorDir(const char *envVar, const std::string &markerGlob) {
    if (const char *env = std::getenv(envVar)) {
        return withTrailingSlash(env);
    }

    std::vector<std::string> matches;
    glob_t g;
    if (glob(markerGlob.c_str(), 0, nullptr, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            std::string marker(g.gl_pathv[i]);
            if (isXilinxDevice(marker)) {
                matches.push_back(marker.substr(0, marker.find_last_of('/') + 1));
            }
        }
    }
    globfree(&g);

    if (matches.size() == 1) return matches[0];

    std::ostringstream msg;
    msg << "vitis_power: found " << matches.size() << " sensor directories matching " << markerGlob;
    for (const auto &m : matches) msg << "\n  " << m;
    msg << "\nSet " << envVar << " to the sensor directory of the card to measure.";
    throw std::runtime_error(msg.str());
}

inline void writeToFile(const std::string &filename, const std::vector<Sample> &samples) {
    std::ofstream outputFile(filename);
    if (!outputFile.is_open()) {
        std::cerr << "vitis_power: error opening " << filename << "\n";
        return;
    }
    outputFile << "time_s,power_w\n" << std::fixed << std::setprecision(12);
    for (const Sample &s : samples) {
        outputFile << s.time_s << "," << s.watt << "\n";
    }
    std::cout << "Power over time was written to " << filename << "\n";
}

// Samples readPower() every `interval` until stop() returns true. A reading is
// always taken before the stop flag is checked, so there is at least one
// sample. Returns the mean power over all samples.
template <class StopFn, class ReadFn>
double sampleUntilStopped(StopFn stop, ReadFn readPower, std::chrono::microseconds interval,
                          bool isWriteToFile, const std::string &filename) {
    std::vector<Sample> samples;
    const auto t0 = std::chrono::steady_clock::now();
    while (true) {
        double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        samples.push_back({t, readPower()});
        if (stop()) break;
        std::this_thread::sleep_for(interval);
    }

    double sum = 0.0;
    for (const Sample &s : samples) sum += s.watt;
    if (isWriteToFile) writeToFile(filename, samples);
    return sum / samples.size();
}

} // namespace detail

class U280 {
    public:
        // sysfs directory with the xmc_* sensor files, e.g.
        // /sys/bus/pci/devices/0000:c3:00.1/xmc.u.19922944/
        static constexpr const char *ENV_VAR = "VITIS_POWER_U280_SYSFS";

        static std::string sensorDir() {
            return detail::resolveSensorDir(ENV_VAR, "/sys/bus/pci/devices/*/xmc.u.*/xmc_12v_pex_vol");
        }

        // Card power in W: 12V PCIe slot + 12V auxiliary connector (mV * mA).
        static double readPower(const std::string &dir) {
            double pex = detail::readValue(dir + "xmc_12v_pex_vol") / 1000 * detail::readValue(dir + "xmc_12v_pex_curr") / 1000;
            double aux = detail::readValue(dir + "xmc_12v_aux_vol") / 1000 * detail::readValue(dir + "xmc_12v_aux_curr") / 1000;
            return pex + aux;
        }

        // Samples card power until `stop` becomes true and returns the mean in W.
        static double measureFpgaPower(std::atomic<bool> &stop, bool isWriteToFile = false,
                                       std::chrono::microseconds interval = DEFAULT_SAMPLE_INTERVAL) {
            const std::string dir = sensorDir();
            return detail::sampleUntilStopped([&stop] { return stop.load(); },
                                              [&dir] { return readPower(dir); },
                                              interval, isWriteToFile, "power_profile_u280.txt");
        }

        // Older interface. The flag must only be written with
        // __atomic_store_n(&flag, true, __ATOMIC_SEQ_CST); prefer std::atomic<bool>.
        [[deprecated("pass a std::atomic<bool> as stop flag")]]
        static double measureFpgaPower(bool &stop, bool isWriteToFile = false,
                                       std::chrono::microseconds interval = DEFAULT_SAMPLE_INTERVAL) {
            const std::string dir = sensorDir();
            return detail::sampleUntilStopped([&stop] { return __atomic_load_n(&stop, __ATOMIC_SEQ_CST); },
                                              [&dir] { return readPower(dir); },
                                              interval, isWriteToFile, "power_profile_u280.txt");
        }
};

class VCK5000 {
    public:
        // hwmon directory of the card, e.g. /sys/bus/pci/devices/0000:27:00.1/hwmon/hwmon7/
        // (check with: xbutil examine -d <bdf> -r electrical)
        //   curr1_input / in0_input: 12V PCIe slot   (mA / mV)
        //   curr2_input / in3_input: 12V aux 0       (mA / mV)
        //   curr3_input / in4_input: 12V aux 1       (mA / mV)
        static constexpr const char *ENV_VAR = "VITIS_POWER_VCK5000_HWMON";

        static std::string sensorDir() {
            return detail::resolveSensorDir(ENV_VAR, "/sys/bus/pci/devices/*/hwmon/hwmon*/curr3_input");
        }

        static double readPower(const std::string &dir) {
            double pex   = detail::readValue(dir + "in0_input") / 1000 * detail::readValue(dir + "curr1_input") / 1000;
            double aux_0 = detail::readValue(dir + "in3_input") / 1000 * detail::readValue(dir + "curr2_input") / 1000;
            double aux_1 = detail::readValue(dir + "in4_input") / 1000 * detail::readValue(dir + "curr3_input") / 1000;
            return pex + aux_0 + aux_1;
        }

        static double measureFpgaPower(std::atomic<bool> &stop, bool isWriteToFile = false,
                                       std::chrono::microseconds interval = DEFAULT_SAMPLE_INTERVAL) {
            const std::string dir = sensorDir();
            return detail::sampleUntilStopped([&stop] { return stop.load(); },
                                              [&dir] { return readPower(dir); },
                                              interval, isWriteToFile, "power_profile_vck5000.txt");
        }

        [[deprecated("pass a std::atomic<bool> as stop flag")]]
        static double measureFpgaPower(bool &stop, bool isWriteToFile = false,
                                       std::chrono::microseconds interval = DEFAULT_SAMPLE_INTERVAL) {
            const std::string dir = sensorDir();
            return detail::sampleUntilStopped([&stop] { return __atomic_load_n(&stop, __ATOMIC_SEQ_CST); },
                                              [&dir] { return readPower(dir); },
                                              interval, isWriteToFile, "power_profile_vck5000.txt");
        }
};

} // namespace vitis_power
