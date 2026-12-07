# Step 18 M0: cells.ml with the cell made two calls deep (make_counter
# calls new_tally): §9.3 of docs/STEP18_CONCURRENCY.md.
# named task... (run in order here); a shared cell is a Shared record, `get` and `set`
# read and write it. Each task makes its own tally with new_tally(): one
# creation point, two cells. `seen` is made by the parent and only read
# by the tasks.
type List = Nil | Cons(head, tail);
type Shared = Shared(val);
{
  def get = fn(c) => c.val;
  def set = fn(c, v) => c.val = v;
  def new_tally = fn(u) => Shared(0);
  def make_counter = fn(u) => new_tally(u);
  def count = fn(t, l) => match l {
    Nil => get(t),
    Cons(h, rest) => { set(t, get(t) + h); count(t, rest) }
  };
  def task1 = fn(xs, seen) => let t = make_counter(0) in { count(t, xs); get(seen) };
  def task2 = fn(ys, seen) => let t = make_counter(0) in { count(t, ys); get(seen) };
  let xs = Cons(1, Cons(2, Nil)) in
  let ys = Cons(3, Nil) in
  let seen = Shared(7) in {
    task1(xs, seen);
    task2(ys, seen);
    println(get(seen))
  }
}
