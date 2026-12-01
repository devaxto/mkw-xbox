// lld's ELF linker in this process, with inputs and outputs in memory: the console build links ~360 MB of objects
// into a ~325 MB image twice (the relocatable and the final link, as tools/ps5/prepare_ps5.py does), which through the
// disk of a PS5 title (about 1.5 MiB/s of writes) would take over an hour. lld reads and writes only files, so
// tools/ps5/ps5_llvm-lld-memory-files.patch adds named in-memory inputs and outputs (lld/Common/Driver.h).
#include "link.h"

#include "lld/Common/Driver.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

LLD_HAS_DRIVER(elf)

extern "C" void lld_mem_input(const char *path, const void *data, size_t len) {
    lld::addMemoryInput(path, llvm::StringRef(static_cast<const char *>(data), len));
}

extern "C" void lld_mem_output(const char *path) { lld::addMemoryOutput(path); }

extern "C" void *lld_take_output(const char *path, size_t *len) {
    char *data = nullptr;
    return lld::takeMemoryOutput(path, &data, len) ? data : nullptr;
}

extern "C" void lld_mem_clear(void) { lld::clearMemoryFiles(); }

extern "C" int lld_link(const char *const *args, int nargs, char **msgs) {
    static std::mutex one_at_a_time;
    std::lock_guard<std::mutex> g(one_at_a_time);
    std::vector<const char *> argv{"ld.lld"};
    argv.insert(argv.end(), args, args + nargs);
    std::string out;
    llvm::raw_string_ostream os(out);
    lld::Result r = lld::lldMain(argv, os, os, {{lld::Gnu, &lld::elf::link}});
    os.flush();
    if (msgs) {
        *msgs = nullptr;
        if (!out.empty()) {
            *msgs = static_cast<char *>(malloc(out.size() + 1));
            memcpy(*msgs, out.c_str(), out.size() + 1);
        }
    }
    return r.retCode;
}
