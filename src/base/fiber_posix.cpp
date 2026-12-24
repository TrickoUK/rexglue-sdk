#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
// Darwin exposes ucontext only with a feature level set before <ucontext.h>.
#define _XOPEN_SOURCE 700
#endif

#include <rex/platform.h>
#if REX_PLATFORM_LINUX || REX_PLATFORM_MAC

#include <rex/platform/thread.h>

#if defined(__APPLE__)
#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // Darwin deprecates the ucontext API
#endif

#include <cassert>
#include <memory>

#include <sys/mman.h>
#include <unistd.h>

#include <rex/math.h>

namespace rex::platform {

namespace {
thread_local Fiber* g_current_fiber = nullptr;
}  // namespace

Fiber* Fiber::GetCurrent() {
  return g_current_fiber;
}

Fiber* Fiber::ConvertCurrentThread() {
  auto f = std::make_unique<Fiber>();
  if (getcontext(&f->context_) == -1) {
    return nullptr;
  }
  f->is_thread_fiber_ = true;
  g_current_fiber = f.get();
  return f.release();
}

Fiber* Fiber::Create(size_t stack_size, void (*entry)(void*), void* arg) {
  auto f = std::make_unique<Fiber>();
  f->entry_ = entry;
  f->arg_ = arg;
  const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t mapped_size = RoundUpNonZero(stack_size, page_size) + page_size;
  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(MAP_NORESERVE)
  flags |= MAP_NORESERVE;
#endif
  void* const mapping = mmap(nullptr, mapped_size, PROT_READ | PROT_WRITE, flags, -1, 0);
  if (mapping == MAP_FAILED) {
    return nullptr;
  }
  f->stack_ = static_cast<u8*>(mapping);
  f->mapped_size_ = mapped_size;
  if (mprotect(mapping, page_size, PROT_NONE) != 0) {
    return nullptr;
  }

  if (getcontext(&f->context_) == -1) {
    return nullptr;
  }
  f->context_.uc_stack.ss_sp = f->stack_ + page_size;
  f->context_.uc_stack.ss_size = mapped_size - page_size;
  f->context_.uc_link = nullptr;
  makecontext(&f->context_, &Fiber::Trampoline, 0);
  return f.release();
}

Fiber::~Fiber() {
  if (stack_) {
    munmap(stack_, mapped_size_);
  }
}

/*static*/ void Fiber::Trampoline() {
  Fiber* f = g_current_fiber;
  f->entry_(f->arg_);
}

void Fiber::SwitchTo(Fiber* target) {
  Fiber* from = g_current_fiber;
  g_current_fiber = target;
  swapcontext(&from->context_, &target->context_);
}

void Fiber::Destroy() {
  if (is_thread_fiber_) {
    if (g_current_fiber == this) {
      g_current_fiber = nullptr;
    }
  } else {
    assert(this != g_current_fiber && "Destroy called on the currently running fiber");
  }
  delete this;
}

}  // namespace rex::platform

#endif  // REX_PLATFORM_LINUX || REX_PLATFORM_MAC
