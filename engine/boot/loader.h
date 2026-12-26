// loader.h -- picks the kernel to start, by the rules of tools/grub.cfg, and puts it into guest memory with the
// multiboot2 information Quin reads.
#pragma once
#include "../memory.h"
#include "files.h"
#include <map>

namespace qv {

struct BootSource {
    Disk *iso = nullptr;                               // the Quin disc
    Disk *system = nullptr;                            // the OS disk, for system updates
    std::string kernelFile, initrdFile;                // for development: files on this PC, used instead of both
    enum class Pick { Normal, Previous, Disc } pick = Pick::Normal;
};

struct BootScreen { uint64_t address; uint32_t width, height; };

struct BootPlan { std::string what, cmdline; FileMap kernel, initrd; Disk *from = nullptr; };

struct EntryPoint { uint32_t eip = 0, eax = 0, ebx = 0; std::string what; };

// What to start, best first: when one turns out damaged, the next is used. Counts a trial start down in grubenv, like GRUB.
std::vector<BootPlan> chooseBoot(const BootSource &s, std::string &err);
bool loadQuin(const BootSource &s, const BootScreen &screen, int cpus, GuestMemory &mem, EntryPoint &entry, std::string &err);

std::map<std::string, std::string> parseGrubenv(const std::string &text);
// Writes the screen size into Quin's own settings, which decide it. False when the disk has none saved yet.
bool setQuinScreen(Disk &system, uint32_t width, uint32_t height);
bool quinScreen(Disk &system, uint32_t &width, uint32_t &height);        // the size saved there
bool putNumber(std::string &json, const std::string &key, uint32_t value);     // without changing the text's length

bool setGrubenv(std::string &text, const std::string &key, const std::string &value);

// ACPI: where the CPUs and interrupt controllers are and how to switch off. Returns the address of the RSDP.
constexpr uint16_t kPm1aControl = 0x604;
uint32_t buildAcpi(GuestMemory &mem, int cpus);

} // namespace qv
