# Own: Ownership Without Annotations

Own is a small language in which every record has one owner, as in Rust,
but nothing is declared: no types, no lifetimes, no `mut`. What a function
does with each parameter (reads it, writes it, or keeps it) is inferred
from the whole program, separately for each way the function is used.
`&x` lends a value and `&mut x` lends it for writing, though at a call
the inferred mode lends without them. A value with a `drop`
is closed exactly once, when its owner's scope ends. A program that breaks
the rules is rejected before it runs, with the reason and the line that
caused it.

This page has two parts. The first shows how to write Own. The second shows
how [`own.lang`](../examples/langs/own.lang) implements it, with no
Own-specific C++, for readers writing their own language after the
[tutorial](TUTORIAL.md). The design, its milestones and its friction log
are in [STEP17_OWNERSHIP.md](STEP17_OWNERSHIP.md), and for sharing and
tasks in [STEP18_CONCURRENCY.md](STEP18_CONCURRENCY.md).

---

## Part 1: Writing Own

### Running a program

```bash
make
./langwb examples/own/stack.own                   # run it (JIT)
./langwb build examples/own/files.own -o files && ./files   # a binary
OWN_ORACLE=1 ./langwb examples/own/files.own      # with run-time checks
OWN_THREADS=1 ./langwb examples/own/counter.own   # tasks on threads
./langwb explore examples/own/apply.own           # see the inferred modes
```

Own frees what it allocates where its owner lets go (Step 19), so its
programs run without Boehm's collector too: a language that is Own plus
`no collector;` (a file `ownnc.lang` with that line, then `own.lang`'s
text, on `LANGWB_LANG_PATH`, and `#lang ownnc`) builds programs that
link no `libgc` and free everything but their globals;
`LANGWB_ALLOC_STATS=1` shows it by kind.

Editors get diagnostics, hover (with each function's parameter modes,
whether a value is shared, and what a task reads and writes) and
go-to-definition from `langwb --lsp`. The examples are in
[`examples/own/`](../examples/own/), each with its `.expected` output; each
`_bad` twin has one mistake per function.

### Values and owners

```text
#lang own
type List = Nil | Cons(head, tail);
type Stack = Stack(items, n);

fn push(s, x) { s.items = Cons(x, s.items); s.n = s.n + 1 }

fn main() {
  let s = Stack(Nil, 0);
  let p = Stack(Nil, 0);
  push(&mut s, p);          # p moves into s
  println(s.n);             # 1
  p.n                       # error: 'p' was moved into 'push' at 10:15
}
```

- **Records and variants** (`type`) have one owner. Numbers, booleans and
  strings are values: they are copied, never moved.
- **Passing an owner moves it**: `f(x)` gives `x` to `f`, and `x` can't be
  used again until it is assigned. So do `let y = x`, storing `x` in a
  field or a new record, returning it, and `match x`.
- **`&x` lends** it for reading, **`&mut x`** for writing. A lend lasts
  while the borrow is used, at most to the end of the statement that made
  it or the block of the `let` that holds it.
- **`copy(e)`** is a deep copy, written for the types `e` can hold. A
  copy of a value with a `drop` is dropped too. A closure that owns what it
  keeps can't be copied, nor a record that holds one.
- **`replace(place, v)`** puts `v` in `place` and gives back the old value.
- **A field can move out to be put back**: `s.items = Cons(x, s.items)` is
  fine (Own has no unwinding), but a field moved out and not put back
  before its owner is used is an error. Replacing the owner whole will do
  too: `x = Node(x.next, 2)` drops what is left of the old `x` (but not if
  its type has a `drop`, which would find the field gone). So it is through a `&mut` borrow or
  a `lock`'s variable; through a `&` borrow a field can't move. Only a
  variable's own field can: for one deeper in (`b.v.w`) use `replace`.

### What a function does with a parameter

Each parameter of each use of a function is **read**, **write** or
**keep**, inferred from its body and from what it calls:

| Mode | When | A caller passes |
|---|---|---|
| keep | the function stores the value, returns it, or passes it to one that keeps it | an owner (it moves), or `copy(...)` |
| write | the function stores into it, or moves a field out and puts one back | `&mut x`, or an owner |
| read | otherwise | anything |

Hover on a function shows its modes and why, per use:
`apply(f, x: keep)` when `f` keeps its argument and `apply(f, x: read)`
when it only reads it. An error points at the reason:

```text
stack_bad.own:28:15: error: needs an owned value, not a borrow
stack_bad.own:10:17: note: push stores it into field 'head' of a new object
```

### Borrows (the rules)

1. **One owner.** A value moved on one path of an `if` is moved after it.
2. **Fields move out only to be put back** (above).
3. **Borrows are second class.** A borrow can be passed, bound to a local
   and read through; it can't be stored in a record or kept by a closure,
   and the only borrow a function may return is one of a parameter (below).
   So Own needs no lifetimes.
   A variable is a borrow all its life, or has a value of its own all its
   life: `let r = &a; r = File(2)` is an error, and so is the other way round.
   (`let l = p` borrows too, if the function only reads the parameter `p`.)
   A borrow can't be used after the block that has what it borrows ends, so a
   block's value can't be a borrow of the block's own variables.
   What an argument borrows is borrowed until the call runs, so a later argument
   can't move it or replace it: `f(&l, eat(l))` is an error.
   A variable can't borrow a value nothing has: `let r = &File(1)` is an error
   (`let r = File(1)` has the value), and so is a part lent out of a value that a
   `match` was given to take apart.
4. **One writer.** While a `&mut` borrow of a place is in use, nothing else
   may use the place or any place overlapping it: `f(&mut s, &s)` is an
   error, and so is reading `s.n` while a borrow of `s` taken earlier is
   used later.
5. **Modes are checked at calls** (the table above).

A `match` on a borrow (`match &t`), or on a parameter the function only
reads or writes, binds borrows of the parts, as Rust's match ergonomics
do: they are not the function's to drop, and while one is in use the value
can't change (`l = Nil` while `h` from `Cons(h, t)` is used later is a rule
4 error; `l.tail = Nil` is fine, `h` borrows `l.head`). A `match` on an
owned value moves its parts out, unless its constructor has a `drop`: then
it is taken apart by borrowing it (`match &e`), as in Rust (E0509).

Patterns nest, and may be numbers, strings, `true` and `false`. The whole
pattern is tested before anything moves, so an arm that doesn't match takes
nothing; the one that does is checked as matches inside one another would
be. What it doesn't name is dropped, and every shell it empties is freed:

```text
fn rotate(t) {
  match t {
    Node(Node(a, x, b), y, c) => Node(a, x, Node(b, y, c)),
    other => other,
  }
}
```

A local bound to a parameter the function only reads or writes (`let x =
b`) is a borrow too: the caller still owns the value. Moving such a value,
or any borrow, into a variable another way (`x = b`, `let x = if c { b }
else { … }`) makes the variable one more holder if rule 8 may share the
value, and is an error otherwise: `can't move 'b' into 'x': it is lent to
this function, and its owner drops it`.

### Returning a borrow

A function may return a borrow of a parameter, or of a part of one:

```text
fn entry_ref(t, k, missing) {        # t: read, missing: read
  match &t {
    Leaf => &missing,
    Node(key, e, l, r) =>
      if k == key { &e }
      else if k < key { entry_ref(&l, k, &missing) }
      else { entry_ref(&r, k, &missing) },
  }
}

let none = Entry("none");
let e = entry_ref(&m.root, 8, &none);   # e borrows m.root and none
m.root = Leaf;                          # error: 'e' is used later (rule 4)
println(e.name);
```

The caller's result borrows each argument the function may return a
borrow of, so the arguments must be borrows (`needs a borrow`), and rule 4
holds for the result as for `let e = &m.root`. A borrow of a local can't be
returned: `fn f() { let e = Entry("a"); &e }` is an error. Hover says
`entry_ref returns a borrow of it`.

### Leaving out `&`

At a call, `&` and `&mut` are optional. An owner (a variable or a field
of one) passed bare to a parameter that reads it is lent, to one that
writes it is lent mutably, and to one that keeps it moves:

```text
push(s, p);        # s: write, lent mutably; p: keep, moves
println(s.n);      # fine
println(p.n);      # error: 'p' was moved into 'push'
```

Writing `&` still says so, and rule 4 holds either way: `extend(b, b)`
with the first parameter written is an error. A borrow bound by `let r =
&x` is still a borrow when passed. Every program in `examples/own/` is in
[`examples/own/implicit/`](../examples/own/implicit/) without them.

### Closures

`|x| e` is a closure. It captures what it names, and the closure's own
modes say how: a capture it only reads is lent, one it writes is lent
mutably, one it keeps is moved in.

```text
let bag = Bag(Nil, 0);
let give = |x| put(&mut bag, x);   # borrows bag mutably while give is used
give(Box(5));
println(bag.n);                     # fine: give is not used again
let take = |y| put(&mut bag, owned);   # owned moves into the closure
take(0);
take(1);                            # error: 'take' was used up by a call
```

A closure that borrows is a borrow (rule 3): it can't be stored or
returned. Make it keep what it captures instead.

A closure that assigns a variable from outside borrows it as `&mut` does, even
if it never reads it: the variable can't be used between two calls of the
closure. It may be made while the variable holds no value, if it only assigns
it, and must leave a value there when it ends.

A `fn` inside a block that names a variable from outside is a closure too, and
follows the same rules. A closure that calls another borrows what that one
does. A closure made in a call's argument can't change what another argument
borrows. A variable a closure took can be assigned again once the closure is
used up, not before.

### Drops

A type may say what dropping one of its values does:

```text
type File = File(name);
type Log = Log(file, lines);
drop File(name) { println(str_concat("close ", name)) }

fn open(name) { File(name) }
fn discard(f) { drop(f) }        # f: keep

fn main() {
  let a = open("a");
  let log = Log(open("log"), 0); # the log owns its file
  a = open("a2");                # the old a closes here
  discard(open("b"));            # closes b
  0                              # the log's file closes, then a2
}
```

- An owner not moved by the end of its scope is dropped there; locals are
  dropped in the reverse of the order they were made.
- `x = e` drops the old value of `x`, after `e` is made.
- An owner passed to a parameter that only reads or writes it is dropped
  after the call, and a call's value thrown away (`open("t");`) at once.
- `p.f = e` drops the old value of `p.f`, unless it was moved out first
  (whatever it was: `l.tail = Nil` drops the old tail). An assignment's
  value is 0, as Rust's is `()`: `fn set(b, e) { b.f = e }` returns
  nothing that `b.f` owns.
- A closure that keeps a value with a drop owns it: the value is dropped
  with the closure (at its scope's end) unless a call used the closure up.
  A closure in a record's field can't be called so, as the record still has
  it: `(r.f)(3)` is an error, and `match r { R(f, m) => f(3) }` is fine.
- A record read out of a value nothing holds (`mk().w`) is an error when
  something else in that value has a `drop`: bind it first.
- A value's fields are dropped after it (a `Log` closes its `File`), and a
  list of files closes each one.
- `drop(x)` drops `x` now: it moves `x`.
- A value with a drop moved on one path of an `if` (or one `match` arm)
  and not the other gets a drop flag, as in Rust: the move sets it, and
  the end of the value's scope drops it only if the flag is clear
  ([`drop_flags.own`](../examples/own/drop_flags.own)). A parameter's
  flag is checked at the end of its function, since the caller no longer
  drops it. Assigning it again after the `if` drops the old value only if
  the flag is clear, then clears the flag. A closure's parameters (when
  its body is a block) have flags too, and a value moved into a closure
  on one path sets its flag where the closure is made, when the closure
  is a `let`'s value or a call's argument. A closure stored straight into
  a field on one path is still an error (`drop(f)` on the other path).
- A parameter assigned a value with a drop has a flag as well: it starts
  clear if the function keeps its argument, set if the argument was lent
  (so `f = open("x")` never drops the caller's value), and the function's
  end drops what the parameter then holds.
- A drop frees the value's memory, after its `drop` and its fields' have
  run (`OWN_FREE=0` leaves it to the collector). Every owned value is
  freed this way, with or without a `drop` (Step 19 M2): freeing is the
  compiler's, `drop` the program's. A `match` that moves an owned value's
  parts out frees its shell. A closure is freed after a call uses it up,
  at the end of a local one that is only called or lent, and after a
  call made with one the callee doesn't keep. The box of a variable a closure
  assigns is freed at the variable's end, if no closure that has it may outlive
  it. One a function makes and returns is freed so by the caller. One that
  owns nothing is counted where another closure, or a record's or a cell's
  field, holds it, and the last holder frees it (Step 24 §15, which lists what
  still isn't freed: a cycle, for one). A value rule 8 shares is
  counted (Step 19 M4): each place that holds it (a variable, a
  parameter that keeps it, a field) is a holder, and the last frees it.
- Strings and cell and mutex handles are copied, not moved, and counted
  (Step 19 M3): a copy into a variable, a field or a result is one more
  holder, a holder's drop one less, and the last frees it (a cell's or a
  mutex's value with it). A call lends them.

### Must-use values (rule 13)

A `drop` suits a value with one sensible ending. A transaction has two,
and which one is the program's decision, so forgetting it should be an
error. `examples/own/tx.own`:

```text
type Tx = Tx(id, amount);
must Tx by commit, rollback;

fn commit(t) { println(t.id); drop(t); }
fn rollback(t) { println(0 - t.id); drop(t); }
```

A `Tx` is let go only by a `drop(t)` written in `commit` or `rollback`.
Anywhere else a drop would let one go, the program is an error:

```text
tx_bad.own:10:6: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)
tx_bad.own:11:58: note: it moves here, but not on every path
```

The message says how the value would be lost: `'t' is overwritten while it
may hold a Tx`, `'b' may be dropped with a Tx in it`, `the closure that keeps
't' may be dropped without a call`. When it is a function's parameter, a note
gives a call that passes it one.

- That covers every drop above: at a scope's end, on one path only, of an
  overwritten value, after a call that only read it, of a value that holds
  one (a list, a closure never called), and a `drop(t)` in another function.
- It is by constructor: with `type Conn = Open(fd) | Closed(why)`,
  `must Open by close;` asks nothing of a `Closed`.
- It never assumes that a loop runs: a `Tx` that only a loop finishes may
  still be there after it, even after `while i < 2` with `i` 0. Finish it
  after the loop (`match v { Some(t) => commit(t), None => 0 }`).
- Functions that pass, hold or return a `Tx` declare nothing. A value moves
  out of what holds it with `match` or `replace`, as any other.
- A `drop Tx(id) { ... }` still runs, at that `drop(t)`.
- A must-use value can't be copied (so not read by `get`), kept in a cell or
  a mutex to its end, or returned from `main`.
- It says that no value is *forgotten*, not that `commit` is reached: a
  program that stops (a division by zero) or never ends finishes nothing.

### Failure: `fail`, `?` and `try`

Code may give up part way (Step 24;
[`parse_m1.own`](../examples/own/m0_failure/parse_m1.own) is a small parser):

```text
fn half(k) { if k > 9 { fail } else { k / 2 } }
fn quarter(k) { let h = half(k)?; half(h)? }
fn main() { try { let q = quarter(8)?; } then { println(q); } else { println("too big"); } }
```

- **`fail`** gives up. **`f(x)?`** calls a function that may fail, and gives up
  if it does. A function with either in its own body may fail; nothing is
  declared. Calling one without `?` is an error, and so is a `?` after a call
  that can't fail.
- **`try { … } then { … } else { … }`**: `then` runs if the first block didn't
  fail, and can use the names it bound; `else` runs if it did. The value is
  that branch's, or 0 if either is left out. A failure in `then` or `else`
  belongs to the code around the `try`.
- What the first block made is dropped, once, when it fails; on success, what
  `then` doesn't use is dropped before `then` runs. A must-use value it began
  has to be finished on that path too (rule 13). `then` and `else` may each
  use up the same outside value: `then { commit(t); } else { rollback(t); }`.
- **A failure undoes what the first block changed outside it:** variables,
  fields (`a.n`, `b.from.n`), and cells, there or in the functions it calls,
  and by an inner `try` that succeeded. `else` sees them as they were.

  ```text
  fn withdraw(a, k) { a.n = a.n - k; if a.n < 0 { fail } }
  fn deposit(a, k) { a.n = a.n + k; if a.n > 100 { fail } }
  fn move_money(a, b, k) { try { withdraw(a, k)?; deposit(b, k)?; } then { 1 } else { 0 } }
  ```

- **Rule 14.** What a `try` does before it fails must be possible to undo. A
  number, a string or a record can be put back. These are errors, each with
  its reason, there or in a function it calls: printing; a `lock`; changing a
  place that holds a value with a `drop`, a must-use value, a closure, a cell
  or a mutex; moving or dropping an outside value, or calling a closure that
  does. So is a `scope` written in the `try`. Do it in `then`.
- A parameter that is lent holds its caller's value: a `try` may change its
  fields, but not give it another record, nor change it inside if it may be one
  of several variants. Put the `try` in the caller.
- What a closure changes is undone too, whether it is made in the `try` or
  before it, called there or passed on:

  ```text
  let x = 1;
  let g = |k| { x = x + k; may(k - 3)?; };
  try { g(5)?; g(2)?; } else { println(x); }   # 1
  ```

  Not for a closure the function was given, one of several (`if c { g } else
  { h }`), or one that changes a name bound more than once in the function: an
  error.
- Hover on a function that may fail, or a call of one, says `May fail.`
- `?` can be anywhere in an expression: `g(a, f(x)?, b)`, `f(x)? + f(y)?`,
  `if f(x)? > 1 { .. }`. The parts run left to right, and one that fails drops
  what those before it made. If a later part that may fail may also change a
  name used before it (`a.n + bump(&mut a)?`), it is an error: give the first
  value a name.
- In a loop, `?` and `fail` leave the loop and what it is in. A path that fails
  ends there, so it may use up a value that the others use later:
  `while c { if bad { rollback(t); fail } .. } commit(t)`. No failure leaves `main`, a task or a `drop`. One in a closure leaves
  the closure, which then may fail: its calls need `?`.
- A function that may fail can't return a borrow, and a name bound to a borrow
  in the first block can't be used in `then`.
- A failure isn't a trap: a division by zero still stops the program.

A call that may fail costs an allocation and a free more, about 35 ns. A `try`
saves each place it may change before it starts, whatever it goes on to
change: a number is copied, and a string, or a record the program never writes
(rule 8), is held once more. A record the program does write is copied whole, as
`copy` would, so a `try` that changes a big tree costs a copy of the tree.

### Sharing (rule 8)

A value that nothing in the program writes, nor anything it reaches, and
whose type has no `drop`, may be used again after it is moved: it is
shared, not moved. DAGs, persistent lists and shared subtrees need no
`Rc` and nothing declared ([`dag.own`](../examples/own/dag.own),
[`persist.own`](../examples/own/persist.own)):

```text
let leaf = Node("leaf", Nil);
let a = Node("a", Cons(leaf, Nil));
let b = Node("b", Cons(leaf, Nil));   # fine: nothing writes a Node
```

What is written is decided per object, not per type: one `Node` written
elsewhere doesn't stop this one being shared
([`dag_split.own`](../examples/own/dag_split.own)). When a write does stop
it, the error after the move says where:

```text
dag_bad.own:23:25: error: 'leaf' was moved into 'Cons' at 22:25
dag_bad.own:22:25: note: moved here
dag_bad.own:17:17: note: it can't be shared: a Node it may be is written here
dag_bad.own:21:2: note: the write is reached through this call
```

### Tasks (rule 9)

`scope { … }` runs its `spawn { … }` tasks, which may all run at the same
time as each other and as the scope's code after them; the scope ends
when they all have. `spawn` goes directly in a scope (not in a loop or a
branch: recurse instead, as `par_map` does). A task borrows what it uses
until its scope ends, so the borrow rules keep tasks apart: two tasks
can't both lend `total` mutably, and the parent can't use what a task
borrows mutably before the scope ends
([`par_sum.own`](../examples/own/par_sum.own)):

```text
par_sum_bad.own:20:33: error: can't lend 'total' mutably while the task spawned at 19:4 borrows it mutably (rule 4)
par_sum_bad.own:19:4: note: spawned here: it may run until its scope ends (rule 9)
```

A variable whose value is copied, such as a number, isn't borrowed, but it is still one
variable: if a task or the code that may run with it assigns it, the other can't use it, nor
call a closure that does ("can't assign to 'g' while the task spawned at 2:30 uses it (rule 9)").

Values nothing writes (rule 8) are shared by every task that reads them
([`par_read.own`](../examples/own/par_read.own)). Tasks run one after
another at the scope's end, the last spawned first: one valid schedule of
a program with no races, so a program's output doesn't depend on it.

### Cells and mutexes (rule 10)

What tasks share and write goes in a cell or a mutex, whose handle is
copied, not moved or lent:

- `shared(v)` makes a cell; `get(c)` reads a copy of its value and
  `set(c, v)` replaces it.
- `mutex(v)` makes a mutex; `lock m as x { … }` lends `x` mutably to its
  value for the block.

Two pieces of code that may run at once (two tasks of a scope, or a task
and its parent's code after the spawn) can't touch one cell with a write
among them, directly or through any function they call. Each cell is told
apart by where it is made and by the task that makes it: a cell each task
makes with one helper is its own ([`cells.own`](../examples/own/cells.own)),
and a race in only some calls of a function names the call
([`par_map.own`](../examples/own/par_map.own)):

```text
counter_bad.own:28:4: error: tasks may race on the shared cell made at 25:13 (rule 10)
counter_bad.own:27:36: note: written here, in the task spawned at 27:4
counter_bad.own:28:37: note: written here, in the task spawned at 28:4
counter_bad.own:25:13: note: help: make it a mutex, or give each task its own cell
```

A cell or a mutex whose value can come to hold a handle to itself, through
any number of records and other handles (`set(c, Holder(c, 2))`), would
never be freed (handles are counted), and is an error where it is made.
Cells are told apart by where they are made, so a cell holding another
cell is fine:

```text
cyc.own:4:10: error: this cell may come to hold a handle to itself (a cycle through it): counted, it would never be freed
```

A mutex's value should be data, not a cell: a cell inside a mutex is
checked as if it weren't locked. A scope that ends inside a `lock` of a
mutex one of its tasks locks would wait forever with threads, and is an
error (rule 11, [`deadlock_bad.own`](../examples/own/deadlock_bad.own)):

```text
deadlock_bad.own:16:6: error: this task may wait forever: its scope ends inside a lock of the mutex made at 12:14, which the task locks (rule 11)
deadlock_bad.own:13:2: note: it is locked here, until after the scope ends
deadlock_bad.own:9:17: note: the task spawned at 16:6 locks it here
```

Locks nest, if the program takes them in some order: no lock of `b` while
`a` is held if anywhere, through any calls, `a` is locked while `b` is, nor
any longer cycle (rule 12). The order is inferred, not declared
([`transfer.own`](../examples/own/transfer.own)):

```text
transfer_bad.own:16:50: error: tasks may wait for each other forever: this locks the mutex made at 12:14 while the mutex made at 13:12 is locked, and elsewhere the order is the other way (rule 12)
transfer_bad.own:16:12: note: it is locked here
transfer_bad.own:9:24: note: the mutex made at 13:12 is locked here while the mutex made at 12:14 is, by the lock at 15:12
transfer_bad.own:13:12: note: help: lock the mutexes in one order everywhere
```

A lock inside a lock of the same mutex waits for itself, and is an error
too ([`relock_bad.own`](../examples/own/relock_bad.own)). Mutexes are told
apart by where they are made, so two made by one helper count as the same,
and so may two held in records of one type. Locks a type's `drop` takes
count where the value is dropped. The oracle (`OWN_ORACLE=1`) records the
order of locks as the program runs, and stops at one that reverses it
([STEP20_LOCK_ORDER.md](STEP20_LOCK_ORDER.md)).

`OWN_THREADS=1`, when a program is compiled, runs each task on a thread
from its spawn to its scope's end, and `lock` takes a lock. A program the
checker accepts gives the same output, up to the order its tasks print in. A task that opens its own scope counts
its subtasks' accesses as its own ([`nested.own`](../examples/own/nested.own)).

### Division

A division whose divisor is always zero is an error, in every call or in
one ([`div_call_bad.own`](../examples/own/div_call_bad.own)):

```
div_call_bad.own:3:19: error: this divisor is always zero in one call
div_call_bad.own:6:10: note: in this call
```

A divisor that only may be zero is not reported; the program stops there
when it is. Hover shows the range an integer is in where it is used
("Range: 1 to 4."), narrowed by the tests around it.

### The oracle

`OWN_ORACLE=1`, when a program is compiled, adds run-time checks: each
value of a type with a `drop` is live when made and must be dropped once.
Dropping it twice, reading a field of it after its drop, or a value still
live when `main` returns stops the program with a message:

```text
own oracle: 1 value(s) with a drop never dropped
```

It also checks moves and borrows, whatever the type. Each variable a
function binds (its `let`s and a `fn`'s parameters) gets a flag, set where
the checker moved it, and counts of its writes and uses; each use checks
the flag. A borrow `let r = &x` (or `&mut x`) notes `x`'s count when it is
made, and each use of `r` checks that `x` wasn't moved, nor written (for
`&mut x`, used at all) since:

```text
own oracle: 'b' used after it was moved (6:45)
own oracle: 'r' used after what it borrows was changed or used while borrowed (rule 4) (6:49)
```

Uses inside a closure aren't checked (a closure captures its variables by
reference, so it would read its maker's flags), nor borrows passed straight
to a call (they last only for the call), nor moves of a field (`x.f`).

It checks sharing and tasks too (Step 18). A value the checker shared is
marked, with what it reaches, and a store into it traps. Each `get` and
`set` is recorded with where the program is in its scopes and tasks, and
two that may run at once, one a write, trap: rule 10, checked exactly in
the order the tasks run:

```text
own oracle: a race (rule 10): a shared cell read while code that may run at the same time writes it (27:46)
own oracle: a shared value written: 'n.label' (4:17)
```

The oracle frees what the program frees, with the collector or without it
(`no collector;`): a freed block the oracle keeps a state for stays
allocated, so its state is still its own when a use after its drop
looks it up (Step 19 M5). Its own bookkeeping is freed too: a variable's
counts are three cells on the heap, freed at its scope's end, and a
borrow's flag is a closure freed at its own.

The checker accepts every program in `examples/own/`, and each runs the same
under the oracle. A trap in an accepted program is a bug in Own. Under the
JIT, `langwb` exits with the trap's status (70) as a built program does,
and says how a program that crashed ended ("killed by signal 11").

Only values of a type with a `drop` are tracked, so most programs give the
oracle nothing to check. `tests/own_drop_everything.py` gives every
constructor a silent `drop C(..) { 0 }`; the checker must then reject the
program or the oracle find nothing. That is how the matching rules above
were found.

`tests/own_must_random.py --programs 200 --seed N` writes random programs and
compares rule 13's errors with what each program really forgets when it runs,
and with the oracle. `tests/pattern_random.py --programs 200 --seed N
--leaks` does so for `match`: which arm runs, what it names, that every item
is dropped once, and that every record is freed.

### What Own leaves out

No `unsafe`, no shared ownership of values that are written (cells and
mutexes aside), no `spawn` in a loop, no arrays, and no lifetimes beyond "a borrow of this parameter". A temporary
lent to a call (`name_of(&lookup(&m, 2))`) is dropped after the call; one
whose borrow the call returns (`inner(&make("t")).name`) lives to the end
of its statement, as in Rust
([`temporaries.own`](../examples/own/temporaries.own)), unless a branch
decides whether it runs; what the statement evaluates before it still
runs first, and temporaries drop in the reverse of their order. A borrow
that outlives the statement (`let r = inner(&make("t"))`) is an error:
bind the temporary to a local first. One record field may hold
closures of different functions, and plain functions: closures that keep
the same captures drop alike (`callbacks.own`); otherwise the drop asks
which function the closure is and drops what that one keeps
(`callbacks_differ.own`). A drop frees its value, with or without a
`drop`; strings, handles and shared values are counted (Step 19). Own checks
the code the program reaches: a function or closure nothing calls gets a
warning ("Own can't fully check this: nothing calls it"), and its
mistakes show once something calls it.

---

## Part 2: How `own.lang` Implements It

Own is one file of guest code: the grammar, macros, a checker and the
drops, written against the workbench's syntax and analysis APIs
([REFERENCE_MANUAL.md](REFERENCE_MANUAL.md)). The workbench pieces it
needed were added as general features any language can use (§7 of the
manual, marked Step 17).

**Lowering.** `&e` and `&mut e` are `own_ref(e)` and `own_mut(e)`:
primitives that are their argument to the analysis but lend it to the
mode pass (`transfer_result_lends`), and are erased by `hook analysis_app`. `match` lowers to `variant_matches` and
`variant_field`, `replace` to a `let` and an assignment, `copy(e)` to a
copy function per value set, written from the analysis's types
(`analysis_type_name`, `analysis_record_field_type_name`).

**Modes.** The workbench's parameter-mode pass reads IFA's flow per
contour: where each parameter's objects go (`analysis_param_mode(call, k)`,
with a reason and the node that caused it). A closure's captures are its
function's first parameters (`analysis_function_param_*`). Whether a
call's result borrows an argument is `analysis_result_borrow(call, k)`,
and a bare owner's lend at a call is chosen by `analysis_param_mode`. Own declares
nothing about modes; `drop` is a primitive that keeps its argument
(`transfer_keeps`).

**The checker** is a `check core lambda`: it walks each function body
with a list of what has moved, what is borrowed and by whom, and reports
the first conflicting action of a borrow at its next use. It runs once per
function on the analyzed program, so it sees the modes of every call.

**Drops.** Only the checker knows what moved, and checks don't rewrite.
So it marks the places that need a drop (`syntax_annotate`, which sets a
property on the node itself): a `let`, an assignment, a field store, a
call argument, a statement's call. The
analysis stage then rewrites them: an `analysis_form_macro` on the `let`
and assignment productions inserts `drop(x)`, and `hook analysis_app` wraps
a call whose arguments are dropped after it. `drop(x)` expands to glue
written per value set, as `copy` is, calling the program's `drop`
declarations, named as each declaration's own binder is (a check leaves it
in the compile-time store, `compile_time_set_syntax`).
A `drop` declaration registers its type in the compilation's compile-time
store (`compile_time_set`), which the checker and the glue read.

**Must-use values** (Step 22). All drops are written by the glue, so rule 13
is checked there: where the glue lets go of a must-use value, it leaves a
call to a primitive, `own_must_lost`, with the number of the drop it is for.
`check output` reports each one a must-use value reaches in the final
program. A `drop(x)` in a function that `must` names (`check core define`
marks them) leaves none. A marker is analyzed per call, so a `Box(1, 2)`
isn't blamed for another `Box`'s `Tx`. One that isn't reported has no code
to run, so it can't go unnoticed.

**Failure** (Step 24). `form_macro`s on `fn`s and `try` rewrite a body that may
fail before anything else sees it: it returns `OwnOk(v)` or `OwnFailed`, and
what follows a `?` is the branch where it didn't fail, so the checker and the
glue meet only calls, `if`s and `let`s. A `try`'s first block gives
`OwnDone(names)` or `OwnGaveUp`. Each asked call is marked, and
`own_f_unasked` compares the marks with the types calls give. `own_f_tries`
walks each first block for rule 14 and notes each outside place it may write:
an assignment's variable, a store's path, and for a call the fields its effects
say it writes (`analysis_effect_fields`), found from its arguments' types.
`own_u_use` checks that each can be saved, as a use of it before the `try`, and
`own_u_expand` adds the saves, the restores and the releases once the checks
have run. (A closure's body is walked too, where it is made in the `try`, or where one
made before it is called or passed on: `own_f_follow`.) `own_u_judge` picks how: a record nothing writes by making its type
counted, as rule 8 does, another by `own_copy`, and a lent one field by field.
`own_f_walk_does` finds output (`analysis_call_primitives`) and locks (effects on
a mutex) in what is called.

**Sharing and tasks** (Step 18). Rule 8 asks the analysis whether a value
is written (`analysis_is_unwritten`, with the write and the call that
reaches it for the notes), and `separate written objects;` keeps one
type's written objects apart from its unwritten ones. `scope` and `spawn`
are grammar and `form_macro`s: a spawn is a closure bound for the rest of
its scope and called at its end, so Own's closure rules make its loans
last to there (rule 9), with no new checker code. A task's closure is
marked `analysis_root`. `shared` and `mutex` make records (`OwnCell`,
`OwnMutex`) whose handles `own_owned` treats as copyable; `separate
objects of OwnCell by site;` keeps cells apart by where they are made and
by task. Rule 10 is part of the checker (`own_races`): for each task, the
cells its call reads and writes (`analysis_effect_*`, through every call)
against those of the code after its spawn.

**The oracle** is the same file with `OWN_ORACLE=1`
(`compile_time_environment`): the glue and two more hooks (`analysis_app`
on constructors, `analysis_field`) keep a state per value in the runtime's
object side table (`_CG_wb_object_state`, bound with `prim … c_call`), and
`main` checks for values never dropped. For Step 18, a shared use marks
what it shares (`_CG_wb_mark_reach`) and a field store checks the mark;
scopes, spawns and tasks tell the runtime's race oracle where the program
is, and `get` and `set` record their accesses (`_CG_wb_access`).

**Threads** (`OWN_THREADS=1`) change the schedule, not what the checker
proves, so the checker sees the same program: a spawn's task call at the
scope's end, marked; after the checks, `hook analysis_app` makes it a
join. Each spawn binds a runner `|t| { t(); 0 }` that the runtime calls on
a new thread (`_CG_wb_spawn`), and `lock` brackets its block with
`_CG_wb_mutex_lock` and `_CG_wb_mutex_unlock`. Rule 11 is part of
`own_races`: the locks around a scope against the mutexes its tasks lock.
