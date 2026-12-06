// A guest fmadd (the recompiler emits std::fma). With an -march that has FMA it must be the host
// instruction, not a call to libm's fma.
#include <cmath>
double GuestFmadd(double a, double b, double c) {
  return std::fma(a, b, c);
}
