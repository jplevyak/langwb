# Step 18 M0: dag.own (docs/STEP18_CONCURRENCY.md §2.3) in minilang.
# leaf has two parents; nothing writes a Node or a List, so every group
# should be unwritten.
type List = Nil | Cons(head, tail);
type Node = Node(label, kids);
{
  def size = fn(n) => 1 + sizes(n.kids);
  def sizes = fn(l) => match l { Nil => 0, Cons(k, rest) => size(k) + sizes(rest) };
  let leaf = Node("leaf", Nil) in
  let a = Node("a", Cons(leaf, Nil)) in
  let b = Node("b", Cons(leaf, Nil)) in
  let root = Node("root", Cons(a, Cons(b, Nil))) in
  println(size(root))
}
