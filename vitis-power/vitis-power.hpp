#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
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


// ---------------------------------------------------------------------------------------
// Several rails at once: total card power, the FPGA core supply (VCCINT, the programmable
// logic), other rails and temperatures, sampled together. Which ones a card exposes varies
// with card, firmware and driver: optional channels are only used if their sensor files
// exist and read, so check Sensors::names().
// ---------------------------------------------------------------------------------------

// One measured quantity: value = scale * sum over terms of (term scale * product of the
// term's files). Power from a voltage (mV) and a current (mA) file: one term {vol, curr},
// scale 1e-6 (W).
struct Channel {
    std::string name;                           // e.g. card_w, vccint_w, fpga_temp_c
    std::vector<std::vector<std::string>> terms;
    double scale;
    std::vector<double> term_scales = {};       // per term (default 1)
};

class Sensors {
    public:
        std::string dir;
        std::vector<Channel> channels;

        std::vector<std::string> names() const {
            std::vector<std::string> n;
            for (const Channel &c : channels) n.push_back(c.name);
            return n;
        }

        // Index of a channel, or -1 if the card does not provide it
        int index(const std::string &name) const {
            for (size_t i = 0; i < channels.size(); i++)
                if (channels[i].name == name) return (int)i;
            return -1;
        }

        // One reading of every channel; NaN for a channel whose files fail to read
        std::vector<double> read() const {
            std::vector<double> v;
            for (const Channel &c : channels) v.push_back(value(c));
            return v;
        }

        // Adds `c` if all its files read now. A required channel that does not read throws.
        void add(const Channel &c, bool required) {
            if (!std::isnan(value(c))) { channels.push_back(c); return; }
            if (required) throw std::runtime_error("vitis_power: cannot read " + c.name + " in " + dir);
        }

        // Extra channels from VITIS_POWER_EXTRA, e.g. "vcc1v2_w=xmc_1v2_vol*xmc_1v2_curr*1e-6;x=file"
        // (files relative to the sensor directory; terms joined with '+', factors with '*',
        // an optional numeric factor is a scale). Channels that do not read are skipped.
        void addFromEnv() {
            const char *env = std::getenv("VITIS_POWER_EXTRA");
            if (!env) return;
            std::stringstream all(env);
            std::string item;
            while (std::getline(all, item, ';')) {
                size_t eq = item.find('=');
                if (eq == std::string::npos) continue;
                Channel c{item.substr(0, eq), {}, 1.0};
                std::stringstream terms(item.substr(eq + 1));
                std::string term;
                while (std::getline(terms, term, '+')) {
                    std::vector<std::string> files;
                    double term_scale = 1.0;
                    std::stringstream factors(term);
                    std::string f;
                    while (std::getline(factors, f, '*')) {
                        char *end = nullptr;
                        double num = std::strtod(f.c_str(), &end);
                        if (end && *end == '\0' && !f.empty()) term_scale *= num;
                        else files.push_back(f);
                    }
                    c.terms.push_back(files);
                    c.term_scales.push_back(term_scale);
                }
                add(c, false);
            }
        }

    private:
        double value(const Channel &c) const {
            double sum = 0.0;
            for (size_t t = 0; t < c.terms.size(); t++) {
                double prod = t < c.term_scales.size() ? c.term_scales[t] : 1.0;
                for (const std::string &f : c.terms[t]) {
                    std::ifstream in(dir + f);
                    double x;
                    if (!in || !(in >> x)) return NAN;
                    prod *= x;
                }
                sum += prod;
            }
            return c.scale * sum;
        }
};

// Samples of every channel of a Sensors over one measurement
struct Profile {
    std::vector<std::string> names;
    std::vector<double> time_s;
    std::vector<std::vector<double>> values;    // values[sample][channel]

    int index(const std::string &name) const {
        for (size_t i = 0; i < names.size(); i++)
            if (names[i] == name) return (int)i;
        return -1;
    }
    // Mean over the samples that read (NaN if the channel is absent or never read)
    double mean(const std::string &name) const {
        int i = index(name);
        double sum = 0.0;
        size_t n = 0;
        if (i >= 0)
            for (const auto &v : values)
                if (!std::isnan(v[i])) { sum += v[i]; n++; }
        return n ? sum / n : NAN;
    }
    double first(const std::string &name) const {
        int i = index(name);
        return i < 0 || values.empty() ? NAN : values.front()[i];
    }
    double last(const std::string &name) const {
        int i = index(name);
        return i < 0 || values.empty() ? NAN : values.back()[i];
    }
};

// Samples every channel every `interval` until `stop` is true (at least one sample)
inline Profile measure(const Sensors &sensors, const std::atomic<bool> &stop,
                       std::chrono::microseconds interval = DEFAULT_SAMPLE_INTERVAL) {
    Profile p;
    p.names = sensors.names();
    const auto t0 = std::chrono::steady_clock::now();
    while (true) {
        p.time_s.push_back(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        p.values.push_back(sensors.read());
        if (stop.load()) break;
        std::this_thread::sleep_for(interval);
    }
    return p;
}

// Writes a profile as CSV (time_s,<channels...>); with a label, a first column `phase`
// holds it, and `append` adds to an existing file without a second header.
inline void writeProfile(const std::string &filename, const Profile &p,
                         const std::string &label = "", bool append = false) {
    std::ifstream exists(filename);
    bool header = !(append && exists.good());
    exists.close();
    std::ofstream out(filename, append ? std::ios::app : std::ios::trunc);
    if (!out) { std::cerr << "vitis_power: cannot write " << filename << "\n"; return; }
    if (header) {
        if (!label.empty()) out << "phase,";
        out << "time_s";
        for (const auto &n : p.names) out << "," << n;
        out << "\n";
    }
    out << std::setprecision(10);
    for (size_t s = 0; s < p.values.size(); s++) {
        if (!label.empty()) out << label << ",";
        out << p.time_s[s];
        for (double v : p.values[s]) out << "," << v;
        out << "\n";
    }
}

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

        // All rails this card exposes (XMC sysfs: voltages in mV, currents in mA, temps in C):
        //   card_w       12V PCIe slot + 12V aux (required; the same as readPower)
        //   pex_3v3_w    3.3V PCIe slot rail
        //   vccint_w     FPGA core supply VCCINT: the programmable logic
        //   fpga_temp_c  FPGA die temperature
        //   hbm_temp_c   HBM temperature
        // plus any channels in VITIS_POWER_EXTRA.
        static Sensors sensors() {
            Sensors s;
            s.dir = sensorDir();
            s.add({"card_w", {{"xmc_12v_pex_vol", "xmc_12v_pex_curr"}, {"xmc_12v_aux_vol", "xmc_12v_aux_curr"}}, 1e-6}, true);
            s.add({"pex_3v3_w", {{"xmc_3v3_pex_vol", "xmc_3v3_pex_curr"}}, 1e-6}, false);
            s.add({"vccint_w", {{"xmc_vccint_vol", "xmc_vccint_curr"}}, 1e-6}, false);
            s.add({"fpga_temp_c", {{"xmc_fpga_temp"}}, 1.0}, false);
            s.add({"hbm_temp_c", {{"xmc_hbm_temp"}}, 1.0}, false);
            s.addFromEnv();
            return s;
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

        // All rails this card exposes (hwmon: mV, mA, milli-C):
        //   card_w         12V PCIe slot + 12V aux 0 + 12V aux 1 (required; as readPower)
        //   vccint_w       FPGA core supply VCCINT (in5_input x curr4_input)
        //   hwmon_temp1_c  temp1_input (check its label in temp1_label)
        // plus any channels in VITIS_POWER_EXTRA. Verify the mapping with
        // `xbutil examine -d <bdf> -r electrical`.
        static Sensors sensors() {
            Sensors s;
            s.dir = sensorDir();
            s.add({"card_w", {{"in0_input", "curr1_input"}, {"in3_input", "curr2_input"}, {"in4_input", "curr3_input"}}, 1e-6}, true);
            s.add({"vccint_w", {{"in5_input", "curr4_input"}}, 1e-6}, false);
            s.add({"hwmon_temp1_c", {{"temp1_input"}}, 1e-3}, false);
            s.addFromEnv();
            return s;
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
