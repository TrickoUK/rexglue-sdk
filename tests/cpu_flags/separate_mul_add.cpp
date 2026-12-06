// A guest fmul followed by a guest fadd, written as the recompiler writes them. With the ReXGlue CPU
// flags the two must stay two roundings: FMA hardware must not fuse them (-ffp-contract=off).
struct Regs {
  double f1, f2, f3, f4;
};
void SeparateMulAdd(Regs& r) {
  r.f1 = r.f2 * r.f3;
  r.f1 = r.f1 + r.f4;
}
double SeparateMulAddExpression(double a, double b, double c) {
  return a * b + c;
}
