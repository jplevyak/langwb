# Step 18 M0: par_map.own in minilang. task_each is the spawned task, one
# per element (a spawn in a loop races with itself). With `show` it only
# reads; with `tally` it writes the cell `total`, made outside the loop:
# a race in that contour only.
type List = Nil | Cons(head, tail);
type Shared = Shared(val);
type Box = Box(v);
{
  def get = fn(c) => c.val;
  def set = fn(c, v) => c.val = v;
  def task_each = fn(f, x) => f(x);
  def par_map = fn(l, f) => match l {
    Nil => 0,
    Cons(h, t) => { task_each(f, h); par_map(t, f) }
  };
  let total = Shared(0) in
  let show = fn(b) => b.v in
  let tally = fn(b) => set(total, get(total) + b.v) in
  let l = Cons(Box(1), Cons(Box(2), Nil)) in {
    par_map(l, show);
    par_map(l, tally);
    println(get(total))
  }
}
