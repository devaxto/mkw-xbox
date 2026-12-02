// One C file to one object, both in memory, by clang's cc1 in this process: the console build compiles the chunks
// rlift hands it (rlift/gen.h's sink) without writing them, since a PS5 title writes at about 1.5 MiB/s. Neither end
// needs a change to clang: the source is a remapped file (PreprocessorOptions::addRemappedFile), and the object goes
// to the stream set with CompilerInstance::setOutputStream, which the code generator takes before it would open -o.
// What cc1_main does otherwise, minus -disable-free's deliberate leak of the whole compiler (~300 MB a file),
// timers and the process-wide fatal-error handler (tools/ps5/clang_bench.cpp found these on the console).
#include "compile.h"

#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/TextDiagnosticPrinter.h"
#include "clang/FrontendTool/Utils.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

static char *dup(const std::string &s) {
    if (s.empty()) return nullptr;
    char *d = static_cast<char *>(malloc(s.size() + 1));
    memcpy(d, s.c_str(), s.size() + 1);
    return d;
}

// What cc1_main registers first; once per process (the registries are global).
static void init_targets() {
    static std::once_flag once;
    std::call_once(once, [] {
        llvm::InitializeAllTargets();
        llvm::InitializeAllTargetMCs();
        llvm::InitializeAllAsmPrinters();
        llvm::InitializeAllAsmParsers();
    });
}

extern "C" void *cc1_compile(const char *const *args, int nargs, const char *path, const char *src, size_t len,
                             size_t *obj_len, char **diag) {
    return cc1_compile_with(args, nargs, path, src, len, nullptr, 0, obj_len, diag);
}

extern "C" void *cc1_compile_with(const char *const *args, int nargs, const char *path, const char *src, size_t len,
                                  const CompileFile *extra, int nextra, size_t *obj_len, char **diag) {
    init_targets();
    std::vector<const char *> argv;
    for (int i = 0; i < nargs; i++)
        if (strcmp(args[i], "-disable-free")) argv.push_back(args[i]);
    std::string messages;
    llvm::raw_string_ostream mout(messages);
    clang::DiagnosticOptions diag_opts;
    auto *printer = new clang::TextDiagnosticPrinter(mout, diag_opts);
    llvm::IntrusiveRefCntPtr<clang::DiagnosticIDs> ids(new clang::DiagnosticIDs());
    clang::DiagnosticsEngine parse_diags(ids, diag_opts, printer, /*ShouldOwnClient=*/false);
    auto inv = std::make_shared<clang::CompilerInvocation>();
    bool ok = clang::CompilerInvocation::CreateFromArgs(*inv, argv, parse_diags, "clang");
    void *result = nullptr;
    if (ok) {
        // RetainRemappedFileBuffers is false by default: the compiler frees the buffer.
        auto &pp = inv->getPreprocessorOpts();
        pp.addRemappedFile(path, llvm::MemoryBuffer::getMemBufferCopy(llvm::StringRef(src, len), path).release());
        for (int i = 0; i < nextra; i++)
            pp.addRemappedFile(extra[i].path, llvm::MemoryBuffer::getMemBufferCopy(llvm::StringRef(extra[i].data, extra[i].len),
                                                                                  extra[i].path).release());
        auto ci = std::make_unique<clang::CompilerInstance>(std::move(inv));
        ci->createDiagnostics(*llvm::vfs::getRealFileSystem(), printer, /*ShouldOwnClient=*/false);
        llvm::SmallVector<char, 0> obj;
        ci->setOutputStream(std::make_unique<llvm::raw_svector_ostream>(obj));
        if (clang::ExecuteCompilerInvocation(ci.get()) && !ci->getDiagnostics().hasErrorOccurred()) {
            result = malloc(obj.size() ? obj.size() : 1);
            memcpy(result, obj.data(), obj.size());
            *obj_len = obj.size();
        }
    }
    delete printer;
    mout.flush();
    if (diag) *diag = dup(messages);
    return result;
}
