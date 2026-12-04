# Step 17 M0: stack.ml with one mistake per line of `main`.
type List = Nil | Cons(head, tail);
type Stack = Stack(items, size);
type Point = Point(x, y);
{
  def push = fn(s, x) => {
    s.items = Cons(x, s.items);
    s.size = s.size + 1
  };
  def size = fn(s) => s.size;
  def main = fn(u) =>
    let s = Stack(Nil, 0) in
    let p = Point(1, 2) in
    let q = Point(5, 6) in {
      push(own_mut(s), p);
      println(p.x);                    # use after move
      push(own_ref(s), Point(3, 4));   # push writes s
      push(own_mut(s), own_ref(q));    # push keeps x
      let r = q in                     # moves q
      let t = if size(own_ref(s)) > 1 then r else Point(0, 0) in
      println(r.y);                    # r moved in one branch
      size(own_ref(s))
    };
  main(0)
}
