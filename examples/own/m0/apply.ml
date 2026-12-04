# Step 17 M0: higher-order calls. Does a parameter's mode follow the
# function passed in, per call site (docs/STEP17_OWNERSHIP.md W2)?
type List = Nil | Cons(head, tail);
type Bag = Bag(items, n);
type Box = Box(v);
{
  def put = fn(b, x) => { b.items = Cons(x, b.items); b.n = b.n + 1 };  # b write, x keep
  def show = fn(b, x) => b.n + x.v;                                      # b read, x read
  def apply2 = fn(f, a, x) => f(a, x);       # a, x: as f does with them
  def bump = fn(x) => x.v = x.v + 1;         # x write
  def peek = fn(x) => x.v;                   # x read
  def each = fn(l, f) => match l {           # l: write with bump, read with peek
    Nil => 0,
    Cons(h, t) => { f(own_mut(h)); each(own_mut(t), f) }
  };
  def main = fn(u) =>
    let bag = Bag(Nil, 0) in
    let b1 = Box(1) in
    let b2 = Box(2) in {
      apply2(put, own_mut(bag), b1);                 # x keep here
      println(apply2(show, own_ref(bag), own_ref(b2)));  # x read here
      each(own_mut(bag.items), bump);                # l write here
      println(each(own_ref(bag.items), peek));       # l read here
      let stash = fn(x) => put(own_mut(bag), x) in   # a closure: writes bag, keeps x
      stash(Box(3));
      bag.n
    };
  main(0)
}
