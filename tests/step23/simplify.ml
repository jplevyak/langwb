# simplify.ml — an expression simplifier (docs/STEP23_PATTERNS.md §6): each
# rule is one arm, its pattern as deep as the rule. Needs Step 23's M2.

type Expr = Num(n) | Var(name) | Add(a, b) | Mul(a, b);

def rule = fn(e) => match e {
  Add(Num(x), Num(y)) => Num(x + y),
  Add(Num(0), a) => a,
  Add(a, Num(0)) => a,
  Mul(Num(x), Num(y)) => Num(x * y),
  Mul(Num(0), _) => Num(0),
  Mul(_, Num(0)) => Num(0),
  Mul(Num(1), a) => a,
  Mul(a, Num(1)) => a,
  _ => e
};
rec simp = fn(e) => match e {
  Add(a, b) => rule(Add(simp(a), simp(b))),
  Mul(a, b) => rule(Mul(simp(a), simp(b))),
  _ => e
} in {
  print(simp(Add(Mul(Num(1), Var("x")), Num(0))));                     # Var("x")
  print(simp(Mul(Add(Num(2), Num(3)), Add(Var("y"), Mul(Num(0), Var("z")))))); # Mul(Num(5), Var("y"))
  simp(Mul(Var("a"), Add(Num(0), Num(0))))                             # Num(0)
}
