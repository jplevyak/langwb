# Step 17 M0: apply.ml's mistakes. Each line of `main` marked `# error`
# should be rejected; the others accepted.
type List = Nil | Cons(head, tail);
type Bag = Bag(items, n);
type Box = Box(v);
{
  def put = fn(b, x) => { b.items = Cons(x, b.items); b.n = b.n + 1 };
  def show = fn(b, x) => b.n + x.v;
  def apply2 = fn(f, a, x) => f(a, x);
  def bump = fn(x) => x.v = x.v + 1;
  def peek = fn(x) => x.v;
  def each = fn(l, f) => match l {
    Nil => 0,
    Cons(h, t) => { f(own_mut(h)); each(own_mut(t), f) }
  };
  def main = fn(u) =>
    let bag = Bag(Nil, 0) in
    let b1 = Box(1) in
    let b2 = Box(2) in {
      apply2(put, own_mut(bag), own_ref(b1));       # error: put keeps x
      println(apply2(show, own_ref(bag), own_ref(b2)));
      each(own_ref(bag.items), bump);               # error: bump writes
      println(each(own_ref(bag.items), peek));
      let stash = fn(x) => put(own_mut(bag), x) in
      stash(own_ref(b2));                           # error: stash keeps x
      bag.n
    };
  main(0)
}
