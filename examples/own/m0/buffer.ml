# Step 17 M0: buffer.own in minilang: a string builder of pieces.
# Expected modes are in the comments; LANGWB_DEBUG_MODES=1 prints them.
type List = Nil | Cons(head, tail);
type Piece = Piece(text);
type Buf = Buf(pieces, count);
{
  def append = fn(b, p) => { b.pieces = Cons(p, b.pieces); b.count = b.count + 1 };  # b write, p keep
  def append_str = fn(b, s) => append(own_mut(b), Piece(s));                   # b write, s read
  def count = fn(b) => b.count;                                        # b read
  def join_list = fn(l) => match l { Nil => "", Cons(h, t) => string_concat(join_list(t), h.text) };  # l read
  def render = fn(b) => join_list(own_ref(b.pieces));                           # b read
  def clear = fn(b) => { b.pieces = Nil; b.count = 0 };               # b write
  def take_pieces = fn(b) => let t = b.pieces in { b.pieces = Nil; b.count = 0; t };  # b write
  def first_piece = fn(l) => match l { Nil => Piece(""), Cons(h, t) => h };  # l keep: takes it apart
  def move_all = fn(dst, l) => match l {                              # dst write, l keep
    Nil => 0,
    Cons(h, t) => { append(own_mut(dst), h); move_all(own_mut(dst), t) }
  };
  def merge = fn(dst, src) => move_all(own_mut(dst), take_pieces(own_mut(src)));       # dst write, src write
  def is_cons = fn(l) => match l { Nil => false, Cons(h, t) => true }; # l read
  def total_len = fn(b) =>                                             # b read
    let cur = own_ref(b.pieces) in
    let n = 0 in {
      while is_cons(own_ref(cur)) do {
        n = n + match cur { Nil => 0, Cons(h, t) => string_length(h.text) };
        cur = match cur { Nil => Nil, Cons(h, t) => own_ref(t) }
      };
      n
    };
  def main = fn(u) =>
    let b = Buf(Nil, 0) in
    let c = Buf(Nil, 0) in {
      append_str(own_mut(b), "ab");
      append(own_mut(b), Piece("cd"));
      append_str(own_mut(c), "ef");
      merge(own_mut(b), own_mut(c));
      println(render(own_ref(b)));
      println(count(own_ref(c)));
      println(total_len(own_ref(b)));
      let f = first_piece(take_pieces(own_mut(b))) in
      println(f.text);
      clear(own_mut(c));
      count(own_ref(b))
    };
  main(0)
}
