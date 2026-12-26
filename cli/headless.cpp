// headless.cpp -- machines without a window: for tests, and for PCs without a desktop. It takes every command quinvm does.
#include "../machines/launch.h"
#include <cstdio>

using namespace qv;

int main(int argc, char **argv)
{
    Options o;
    o.machine.sound = MachineConfig::Sound::Silent;      // nobody sits in front of it
    o.machine.name = "headless";
    int r = parseOptions(argc, argv, o);
    if (r == -2) { char *help[] = {argv[0], const_cast<char *>("help"), nullptr}; return parseOptions(2, help, o); }
    if (r == -3) { fputs("This QuinVM has no windows. quinvm log, stats, rebuild and gdb do the same in the terminal.\n", stderr); return 1; }
    if (r != -1) return r;
    o.headless = true;
    if (o.engine == SavedMachine::Engine::Auto) o.engine = engineProblem().empty() ? SavedMachine::Engine::Own : SavedMachine::Engine::Qemu;
    return runPlain(o);
}
