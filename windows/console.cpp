// console.cpp -- quinvm.com, which is what `quinvm` in a terminal runs. Windows wants a program to be made for terminals
// or for windows, not both: this one answers the commands itself and leaves everything with a window to quinvm.exe.
#include "../engine/pc.h"
#include "../machines/launch.h"
#include <windows.h>

using namespace qv;

int main(int argc, char **argv)
{
    Options o;
    std::string program = windowProgram(), err;
    int r = parseOptions(argc, argv, o);
    if (r > -1) return r;
    if (r == -1 && o.headless) {
        if (o.engine == SavedMachine::Engine::Auto) o.engine = engineProblem().empty() ? SavedMachine::Engine::Own : SavedMachine::Engine::Qemu;
        return runPlain(o);
    }
    Process p;
    Process::How how{.args = {program}, .with = false, .output = Process::How::Nowhere, .errors = Process::How::Nowhere, .seconds = 0, .environment = {}};
    for (int i = 1; i < argc; i++) how.args.push_back(argv[i]);
    if (r == -1) {                                     // the machine's window, and its log goes here
        how.output = how.errors = Process::How::Here;
        how.environment = {{"QUINVM_CONSOLE", "1"}};
        SetConsoleCtrlHandler([](DWORD) -> BOOL { return TRUE; }, TRUE);       // it decides itself what Ctrl+C does
    }
    if (!p.start(how, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    return r == -1 ? p.wait() : 0;
}
