# Step 18 M1 (FT-2): dag_split with a helper both nodes pass through. The
# store walk is call-context matched, so `pass` doesn't merge root (written)
# with leaf (not).
type List = Nil | Cons(head, tail);
type Node = Node(label, kids);
{
  def size = fn(n) => 1 + sizes(n.kids);
  def sizes = fn(l) => match l { Nil => 0, Cons(k, rest) => size(k) + sizes(rest) };
  def rename = fn(n) => n.label = "renamed";
  def pass = fn(n) => n;
  let leaf = Node("leaf", Nil) in
  let root = Node("root", Cons(leaf, Nil)) in
  let l2 = pass(leaf) in
  let r2 = pass(root) in {
    rename(r2);
    println(size(l2))
  }
}
