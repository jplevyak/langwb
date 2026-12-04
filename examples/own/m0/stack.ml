# Step 17 M0: stack.own (docs/STEP17_OWNERSHIP.md §2.1) in minilang.
type List = Nil | Cons(head, tail);
type Option = None | Some(val);
type Stack = Stack(items, size);
type Point = Point(x, y);
{
  def push = fn(s, x) => {
    s.items = Cons(x, s.items);
    s.size = s.size + 1
  };
  def pop = fn(s) =>
    let t = s.items in {
      s.items = Nil;
      match t {
        Nil => None,
        Cons(h, rest) => { s.items = rest; s.size = s.size - 1; Some(h) }
      }
    };
  def size = fn(s) => s.size;
  def sum_x = fn(l) => match l { Nil => 0, Cons(h, rest) => h.x + sum_x(rest) };
  def total = fn(s) => sum_x(s.items);
  let s = Stack(Nil, 0) in
  let p = Point(1, 2) in {
    push(own_mut(s), p);
    push(own_mut(s), Point(3, 4));
    println(size(own_ref(s)));
    println(total(own_ref(s)));
    match pop(own_mut(s)) { None => 0, Some(q) => q.x }
  }
}
