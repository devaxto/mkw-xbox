// On-console compile benchmark, run as a PS5 *title* (CPUs 0-12) rather than a payload (CPUs 9, 11, 13-15):
// phase 2 of docs/ps5/on-console-build.md. It links clang's frontend in and runs each compile in-process on a
// worker thread, the way a "Build on this PS5" button would, and times runs of 1..N threads.
//
// Input: /data/clangprobe/bench/jobs.txt, written by tools/ps5/build_clang_bench.py:
//   run <label> <threads>                 starts a run; the job lines after it make up its work list
//   job <arg>\t<arg>\t...                  one cc1 command line (no "-cc1", no "-disable-free")
// Output: /data/clangprobe/bench/result.txt (and stderr, which reaches klog): CPU mask, then per job
// "job <run> <seconds> <rc> <output>" and per run "run <label> threads=<n> wall=<seconds>".
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/TextDiagnosticBuffer.h"
#include "clang/FrontendTool/Utils.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/VirtualFileSystem.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <pthread.h>
#include <pthread_np.h>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char *Dir = "/data/clangprobe/bench";
constexpr const char *WorkDir = "/data/clangprobe/w";

struct Job {
  std::vector<std::string> Args;
  std::string Output;
};
struct Run {
  std::string Label;
  int Threads = 1;
  std::vector<Job> Jobs;
};

FILE *Out;
std::mutex OutLock;

void say(const char *Fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *Fmt, ...) {
  char Buf[1024];
  va_list Ap;
  va_start(Ap, Fmt);
  vsnprintf(Buf, sizeof Buf, Fmt, Ap);
  va_end(Ap);
  std::lock_guard<std::mutex> G(OutLock);
  fprintf(Out, "%s\n", Buf);
  fflush(Out);
  fprintf(stderr, "clang_bench: %s\n", Buf);
}

double now() {
  timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return T.tv_sec + T.tv_nsec / 1e9;
}

// What cc1_main does, minus -disable-free's deliberate leak of the whole CompilerInstance (~300 MB a file),
// timers and the fatal-error handler (process-wide, so not per thread).
int compile(const std::vector<std::string> &Args) {
  std::vector<const char *> Argv;
  for (const std::string &A : Args)
    Argv.push_back(A.c_str());
  llvm::IntrusiveRefCntPtr<clang::DiagnosticIDs> DiagID(new clang::DiagnosticIDs());
  clang::DiagnosticOptions DiagOpts;
  auto *DiagsBuffer = new clang::TextDiagnosticBuffer;
  clang::DiagnosticsEngine Diags(DiagID, DiagOpts, DiagsBuffer);
  auto Invocation = std::make_shared<clang::CompilerInvocation>();
  bool Ok = clang::CompilerInvocation::CreateFromArgs(*Invocation, Argv, Diags, "clang");
  auto Clang = std::make_unique<clang::CompilerInstance>(std::move(Invocation));
  Clang->createDiagnostics(*llvm::vfs::getRealFileSystem());
  if (!Clang->hasDiagnostics())
    return 2;
  DiagsBuffer->FlushDiagnostics(Clang->getDiagnostics());
  if (!Ok)
    return 3;
  return clang::ExecuteCompilerInvocation(Clang.get()) ? 0 : 1;
}

void *worker(void *Arg) {
  auto *Ctx = static_cast<std::pair<Run *, std::atomic<size_t> *> *>(Arg);
  Run &R = *Ctx->first;
  for (size_t I; (I = Ctx->second->fetch_add(1)) < R.Jobs.size();) {
    double S = now();
    int Rc = compile(R.Jobs[I].Args);
    say("job %s %.2f %d %s", R.Label.c_str(), now() - S, Rc, R.Jobs[I].Output.c_str());
  }
  return nullptr;
}

std::vector<Run> readJobs(const std::string &Path) {
  std::vector<Run> Runs;
  std::ifstream In(Path);
  for (std::string Line; std::getline(In, Line);) {
    if (Line.rfind("run ", 0) == 0) {
      std::istringstream S(Line.substr(4));
      Run R;
      S >> R.Label >> R.Threads;
      Runs.push_back(std::move(R));
    } else if (Line.rfind("job ", 0) == 0 && !Runs.empty()) {
      Job J;
      std::istringstream S(Line.substr(4));
      for (std::string A; std::getline(S, A, '\t');)
        J.Args.push_back(A);
      for (size_t I = 0; I + 1 < J.Args.size(); I++)
        if (J.Args[I] == "-o")
          J.Output = J.Args[I + 1];
      Runs.back().Jobs.push_back(std::move(J));
    }
  }
  return Runs;
}

} // namespace

int main() {
  std::string Result = std::string(Dir) + "/result.txt";
  Out = fopen(Result.c_str(), "w");
  if (!Out) {
    fprintf(stderr, "clang_bench: cannot write %s\n", Result.c_str());
    return 1;
  }
  uint64_t Mask[2] = {0, 0};  // 16-byte set: the PS5 refuses the SDK's 32-byte cpuset_t with ERANGE
  int Rc = pthread_getaffinity_np(pthread_self(), sizeof Mask, (cpuset_t *)Mask);
  say("start cpumask rc=%d mask=%#llx", Rc, (unsigned long long)Mask[0]);
  // A title may not chdir (01/12/2026: it failed although files under /data open fine), so the job lines carry
  // cc1's -working-directory and absolute outputs instead. Logged for the record only.
  if (chdir(WorkDir) != 0)
    say("note chdir %s failed: errno=%d (%s)", WorkDir, errno, strerror(errno));
  llvm::InitializeAllTargets();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmPrinters();
  llvm::InitializeAllAsmParsers();
  std::vector<Run> Runs = readJobs(std::string(Dir) + "/jobs.txt");
  say("runs %zu", Runs.size());
  for (Run &R : Runs) {
    std::atomic<size_t> Next{0};
    std::pair<Run *, std::atomic<size_t> *> Ctx{&R, &Next};
    std::vector<pthread_t> Threads(R.Threads);
    pthread_attr_t Attr;
    pthread_attr_init(&Attr);
    pthread_attr_setstacksize(&Attr, 16u << 20);  // clang's own threshold is 8 MiB
    double S = now();
    for (pthread_t &T : Threads)
      pthread_create(&T, &Attr, worker, &Ctx);
    for (pthread_t &T : Threads)
      pthread_join(T, nullptr);
    say("run %s threads=%d jobs=%zu wall=%.2f", R.Label.c_str(), R.Threads, R.Jobs.size(), now() - S);
  }
  say("done");
  fclose(Out);
  return 0;
}
