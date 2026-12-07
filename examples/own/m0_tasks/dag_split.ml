# Step 18 M0: dag_split.own in minilang. root is renamed; leaf (shared by
# a and b) is not. W2 should put root and leaf in different groups, so
# leaf's stays unwritten.
type List = Nil | Cons(head, tail);
type Node = Node(label, kids);
{
  def size = fn(n) => 1 + sizes(n.kids);
  def sizes = fn(l) => match l { Nil => 0, Cons(k, rest) => size(k) + sizes(rest) };
  def rename = fn(n) => n.label = "renamed";
  let leaf = Node("leaf", Nil) in
  let a = Node("a", Cons(leaf, Nil)) in
  let b = Node("b", Cons(leaf, Nil)) in
  let root = Node("root", Cons(a, Cons(b, Nil))) in {
    rename(root);
    println(size(root))
  }
}
