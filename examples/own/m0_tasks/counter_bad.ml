# Step 18 M0: counter_bad.own in minilang. `seen` is made by the parent
# and written by both tasks: a real race, which no split may hide.
type List = Nil | Cons(head, tail);
type Shared = Shared(val);
{
  def get = fn(c) => c.val;
  def set = fn(c, v) => c.val = v;
  def task1 = fn(seen) => set(seen, get(seen) + 1);
  def task2 = fn(seen) => set(seen, get(seen) + 1);
  let seen = Shared(0) in {
    task1(seen);
    task2(seen);
    println(get(seen))
  }
}
