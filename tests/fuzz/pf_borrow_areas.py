"""The areas of the borrow generator beyond the first templates (#1111).

pf_borrow.py's families (life, iter, consume, pinned) carry a pointer to a
`Cell` through a handful of fixed holders. The areas here build programs out
of the rest of the language, each a function of the generator `g` (a
pf_borrow.BorrowGen) that returns the body of `scenario()`:

  lang     a pointer to storage of one kind carried into a holder built from
           the type system: a generic object (`Holder[T]`, a `Bag[T]` of
           `[*T]`), a `Map[Int, *Cell]`, an enum payload (`Ref`, the generic
           `Opt[*Cell]`), a tuple, a nested object (a value field of object
           type, written directly, through a `patch` method or a `var`
           parameter), an interface value or a list of them, a closure
           returned by a function or kept by an object; the pointer goes
           through generic functions, tuples and deeper call chains, the
           store through `var` parameter helpers, recursion and mutual
           recursion. Storage: a block, a loop turn, heap, arena, `shared`,
           a list element or a narrowed nullable `var` lent to one call, a
           callee's frame, a captured `var` whose cell a closure keeps or
           not. Near misses keep the storage alive (a restore to a later
           save point, a second `shared` handle, a kept closure) or put a
           live pointer back before the read.
  iter2    a list (plain, soa, `shared`), a map or a set changed while a
           `for` loop, a callee given a closure, an element method or a
           nested loop holds it; the change comes from a lambda, a named
           function, a `var` parameter, a generic, a method, an interface
           method or a chain of calls.
  conc     what a task shares (B7): captured `var`s, globals through call
           chains, `shared` objects through two handles, pointers captured
           or sent on channels, `task(a)` helpers, `threadsafe` types and
           bounds, locks.
  shapes   loops with break, continue and early return, nested matches,
           deep call chains and recursion, large functions made of
           pf_stmt's scalar statements around a `lang` scenario.
  views    `view()`, `slice()`, `view_mut()` of a local or global list
           changed while the view is live, and views passed to calls.
  comptime `comptime for` over fields and `comptime if` in an interface
           default that clears pointer fields, generic helpers, values
           computed at compile time.
  stdlib   declared summaries of the standard library: raylib's
           `Image.unload` (`consumes(self)`), pointers kept in a `Mutex` or
           an `RWLock` through guards, `StringBuilder.bytes()`.
  operand  an operand read in place and a later operand of the same call,
           construction, operator or interpolation that replaces or empties
           the place (#1522); drawn only when PF_BORROW_AREAS names it.
  operandlent a callee lends a place of its receiver, of a `var` parameter
           or behind a handle to a call of its own while it runs a function
           it was given, and the function changes the place (#1534); drawn
           only when PF_BORROW_AREAS names it.
  operandfn a function value read out of a global, a field or an element
           and run, or given to a list stage or a call, whose function gives
           that place another one while it runs (#3365): accepted, and what
           the closure holds is alive to its end. The break is a String or a
           list of a global lent beside such a function. Drawn only when
           PF_BORROW_AREAS names it.
  chanlocal a channel declared in a task, a closure or a parallel loop body
           carries a pointer to a local of that body, and the local's block
           ends before the receive (#1639); drawn only when PF_BORROW_AREAS
           names it.
  chanreach the same pointer on a channel that reaches another thread or
           not, declared in the function or in bodies inside one another,
           behind a `shared` handle or not, carried as it is or in an
           object; drawn only when PF_BORROW_AREAS names it.

  paths     a condition tested more than once: a pointer carried into a
            holder, its storage ended and the holder read, each under the
            condition, its negation, another one or none, in a function or
            in the turns of a loop (#3339); drawn only when PF_BORROW_AREAS
            names it.

  freepaths  as `paths`, for an object that is released, used and released
            again, each under a test of a condition (#3386); drawn only
            when PF_BORROW_AREAS names it.

  condforms  a program of `paths` or `freepaths` with each test written in
            another way that asks the same (#3387); drawn only when
            PF_BORROW_AREAS names it.

  condvars  a program of `paths` or `freepaths` with each condition in a
            `var`, which some of them change on the way (#3387); drawn only
            when PF_BORROW_AREAS names it.

  wide      a function that changes many lists (40 to 119, around and past
           the 48 the checker once kept per function, #1724), by itself,
           through helpers that share them out, a chain of helpers or two
           functions that call each other; the lists are globals, fields of
           its receiver, of a `var` parameter or of an object in one. A
           `for` loop over one of them calls it, or it then lets go of a
           `shared` handle a pointer was taken from; drawn only when
           PF_BORROW_AREAS names it.

  blocks    a list changed, under a `for` loop over it, by code no call in
           the loop names (#1725): the `drop` block of a value that ends
           there, the `copy` block of one that is copied, an `init`, a
           lambda a callee writes and runs, each directly, in a function
           the loop calls or in a closure it runs; and a function given to
           a callee that runs it in its own loop over a global. Near
           misses, which are exact: another list is changed, the value is
           only looked into, the statement comes after the loop, the callee
           does not run the function in its loop; drawn only when
           PF_BORROW_AREAS names it.

  clash     a function that holds a list under one name (a `for` loop over
           a list of its receiver, of a `var` parameter, behind a handle it
           is given, or of a global) and changes a list under another (a
           global, its receiver, a second parameter), called so that the
           two names are one place (#1765): the receiver is the global, the
           argument is, one handle is given twice; directly or through
           functions that hand the place on. Near misses, which are exact:
           the call gives two different places, the other list is changed,
           the change comes after the loop; drawn only when
           PF_BORROW_AREAS names it.

  values    a list changed, under a `for` loop over it, by a function the
           loop reaches through a function value it can see (#1763): a
           `val` bound to the function, to a lambda that calls it, to
           another such `val` or to the function that runs it, called by
           its name or given to a function that calls what it is given,
           in the loop's function or in one it calls; and a callee that
           runs the function it is given in its own loop over a global
           through a `val` bound to its parameter or to a lambda that
           calls it. Near misses, which are exact: another list is
           changed, the value is run after the loop, it is bound or handed
           to a function that never calls it; drawn only when
           PF_BORROW_AREAS names it.

  elemconst two inner lists of one list with constant indices that differ
           (#3283): one is read by a loop and the other cleared in its
           body, for a local, a global, a field of `self` and a `var`
           parameter. A break turns the outer list beside the change, in
           the body, a function or a closure, or has the index the loop
           reads; drawn only when PF_BORROW_AREAS names it.

  elempath  a list reached through an element of another list (#1764):
           a row of a list of lists, a list in a field of an element of a
           list or of an array of fixed size, the outer list a global, a
           local or a field. It is iterated as `xs[i]`, `xs.get(i)`, a
           field of the variable of a loop over `xs`, or by a function or
           a method that runs what it is given in such a loop; the body, a
           function it calls, a closure it runs or the function given
           replaces or shrinks the outer list, assigns the element, or
           replaces or clears the inner list. Near misses, which are
           exact: the twin list is changed, the outer list only grows, the
           statement comes after the loop; drawn only when
           PF_BORROW_AREAS names it.

  handlerecv a method called through a `shared` handle in an element of a
           list, which the function value it is given changes (#3285). A
           break has a receiver or an argument that lies in the element;
           drawn only when PF_BORROW_AREAS names it.

  hcopy     a local `val` that copies a global `var` handle, a second name
           of the global's object (#1769): a `for` loop over the list
           behind one name whose body, a function it calls or a lambda it
           runs changes the list through the other; the copy made in the
           scenario or in a function it calls, copied again, or given to a
           function that loops over the list behind its parameter and
           changes it through the global. Near misses, which are exact:
           the global is assigned between the copy and the loop (itself,
           in a function, through a `var` parameter, in a lambda, through
           a `val` bound to a function), the copy is of a new object, the
           other list is changed, the change comes after the loop. Breaks
           too (#1826): the global is assigned later in the block, a lambda
           mentions the copy, the loop runs a function parameter. Listed
           gap (`global_handle_copy`): the handle is read out of a field
           of a global; drawn only when PF_BORROW_AREAS names it.

  carried   a value the callee does not hold itself (an interface value,
           an optional one, a recursive enum, an object holding one, a
           fixed array of strings) lent by value to a function of the
           program, and the function value that replaces the place it was
           read from carried to the callee in an object, an object inside
           one, a list, a handle, a global, the receiver, an interface
           value, or an object handed on to another function, or the
           callee assigns the place by name (#2050). No operand has a
           function type. Accepted in the default mode, run under
           valgrind, and the number the callee read is checked. Near
           miss: another place is changed; drawn only when
           PF_BORROW_AREAS names it.

  forkept   the variable of a `for` loop, or a part of it, lent by value
           to a function of the program or matched with an arm that reads
           its payload in place, while the element the variable copied is
           replaced by the callee, a function it calls or a function value
           (#2136). The keep and the hold are taken on the element.
           Accepted in the default mode, run under valgrind with its
           numbers checked; drawn only when PF_BORROW_AREAS names it.

  undermethod a `for` loop over a list of interface values started inside a
           method that is running on an element of that list and changes
           its receiver in the loop (#2473): the round of the receiver
           reads it where it lies, whatever the layout of the implementor,
           and the call is E0377 with the checker on. Near misses, which
           are exact: the receiver is an element of another list, the
           change comes after the loop, the loop changes nothing; drawn
           only when PF_BORROW_AREAS names it.

  ifaceelem an element of a list of interface values lent by value to a
           function of the program while the element is replaced by a
           function value, the callee or a later operand (#2033). The
           element is held by its entry in the order of the list and the
           list is pinned: a replacement, a `reverse()` and a push within
           the capacity run and the callee reads what it was lent; `clear`,
           `remove`, `insert`, growing and a new list stop at the pin.
           Accepted in the default mode, run under valgrind with its
           numbers checked; drawn only when PF_BORROW_AREAS names it.

  paramcheck a null check of a `var` parameter or of a field path through
           a `shared` handle, and what stands between it and the read of
           the place as what the check found (#2219, #2080): every place
           where code runs that the function cannot see into
           (src/analyzer/unseen_code.h), the caller's variable reached
           through a global, a closure of the caller, a second `var`
           parameter or a handle. A read after such a place is E0204 (E0377
           for an operand used in place) on every build, whether the code
           assigns null or not; the near misses, which are exact, are
           accepted in the three modes and run under valgrind with their
           output computed; drawn only when PF_BORROW_AREAS names it.

  elemview  `elemwrite` with a view (#2204): the loop is over a view of the
           list, or the element is written through a writable view of it.

  elemroute `elemwrite` by the routes the rule of #1538 did not follow
           (#2135): the list is a `shared` list kept in a field and the
           change is written in the body of the loop (an error of every
           build) or made by a method of its owner; or the change is made
           by a method called through an interface, by a function value
           read out of a field or out of a list (an error with the
           checker, and a read of freed memory under valgrind). Near
           misses, which are exact: the twin list, after the loop, the
           loop variable read before the call only, a number stored in
           the element, a place behind a list stored in it; drawn only
           when PF_BORROW_AREAS names it.

  viewread  a view read after a function that was called changed what it is
           a view of (#2228): a list, the bytes of a String, an array of
           fixed size or a short String stored in an element of a list
           that grows, a list in an element that is lost, a bounded
           vector that loses elements. See area_viewread.

  viewcall  an element reached through a view that a call borrows until
           it returns (a pointer or `var` parameter, a receiver), while the
           callee changes what the view is a view of (#2747). See
           area_viewcall.

  viewlent  a value lent out of an element of a view parameter while the
           function that lends it makes a change (#2734): the call that
           gives the view is rejected. See area_viewlent.

  viewnames a view of a part of an element read after a function gave the
           element another value, through a view that has no one list to
           name it by (#2427): a `var` view that is assigned, the value of
           a `match`, a copy of a view parameter. See area_viewnames.

  builder  a StringBuilder changed under a copy of its bytes or a view of
           its buffer (#2344): in an element of a list, an array of fixed
           size or a bounded vector under the loop that reads the element,
           or under a view of its bytes or of its spare room. See
           area_builder.
  viewlater a view held behind a `shared` handle by a closure that outlives
           the function that wrote it and captured the handle as a
           parameter, read after a change behind a global or a second
           parameter that the caller makes the same object (#2667). See
           area_viewlater.
  viewgiven a view held behind a `shared` handle by a closure that its
           function gives to a function value which runs it during the
           call (a function parameter, an interface, a stored function
           value, a later entry of the function), read after a change
           behind a global or a second parameter that the caller makes the
           same object (#2698). See area_viewgiven.
  viewfn   a view reached or changed through a lambda called in place,
           the result of a function value, a function with an optional
           parameter beside its view parameter, a view of a part of an
           argument, `reduce`, or a `var` view parameter (#2696). See
           area_viewfn.
  viewroute `viewread` by the routes the rule of #2228 did not follow
           (#2376): the change is made by a method called through an
           interface, by a function value read out of storage, or by a
           function given beside the view to a function the reader was
           given. See area_viewread.
  viewelem a view of a part of an element of a `var` view that is
           assigned, read after a function that was called changed the
           part (#2721). See area_viewelem.
  fixedview an array of fixed size or a bounded vector inside an element,
           written through a writable view of it by a function, under the
           loop over the list the element is in (#2749). See
           area_fixedview.
  vieworigin a view of a list in an object behind a `shared` handle, read
           after the list was changed behind a second handle to the object
           that is the result of a call, a `var` that was assigned, a name
           bound by a tuple pattern or the parameter of a lambda (#2665).
           See area_vieworigin.
  viewrepoint a view written as an operand, of a list or a String in an
           object behind a `shared` handle, read after the place the handle
           was read out of was changed (#2674). See area_viewrepoint.
  viewhandle a view of a list in an object behind a `shared` handle, read
           after the list was changed behind a handle that has no name: one
           read out of a field, an element or the result of a call (#2646).
           See area_viewhandle.
  viewgivenfn `viewread` with the view held by a function that runs a
           function it is given, reached through a function value (#2570).
           See area_viewgivenfn.
  viewbeside a function value that is given a `shared` handle beside a
           function, with the view of what lies behind the handle held by
           the function behind the value (#2645). See area_viewbeside.
  viewplaces a function with a name that is given to a function parameter
           and called there with handles, or a view and a handle: it holds
           a view behind one while it changes what lies behind another, or
           a global (#2666). See area_viewplaces.
  viewlambdarun a lambda that is run with places (called by the name of its
           `val`, given to a function that calls it with places), with a
           view held behind one of them while what is behind another is
           changed (#2677). See area_viewlambdarun.
  viewclosure a closure that is given to a function parameter and calls
           another function parameter with a handle: the caller names a
           function that holds a view while it runs what it is given and a
           function that changes what its handle leads to (#2697). See
           area_viewclosure.
  viewunnamed the routes by which such a change reaches the view without a
           place the caller can name: a handle read out of a field or
           returned by a call, a lambda given to a helper, a holder kept
           and called out of storage, a local a closure captured (#2909,
           #2910, #2911). See area_viewunnamed.

  elemunpinned a loop over an array of fixed size or a bounded vector
           (as a global, in a global object, in an element of a list) whose
           elements are released by a method called through an interface, a
           function that makes that call or a function value read out of a
           field (#2288): the vector is emptied or loses an element, it or
           a place around it is given another value, the list on the way
           loses or replaces the element. Near misses, which are exact: the
           vector, or the list on the way, is added to; after the loop; the
           loop is left right after the change. Reading the variable before
           the change only is no near miss: the next round reads its
           element as the loop copied it.

  viewparam a view of a String, fixed array or bounded vector parameter,
           which is a view of the place the caller read the argument from
           (#2781): E0377 on every build when the call changes the place,
           and the near misses assert what the view holds. See
           area_viewparam.

  viewblock a view kept in a variable and read after the block of what it
           is a view of has ended (#2710): E0369 on every build, E0370 for
           a change of the list or the subject a loop variable or a payload
           sits in, and the near misses, which are exact. See
           area_viewblock.

  lentresult the result of a call that an element of a growable list was
           lent to, used where it is written (#2754): the pointer comes
           back by itself, in an object, in a list, in a generic box,
           through a chain of such calls, from callees small enough to be
           inlined or not, and is given to a function, read, returned or
           put in a literal. E0376 with the checker, a stop at the stale
           pointer in a default build. Near misses, which are exact: the
           callee returns a pointer to something else, a number, a value
           whose pointer is not read; the result is a statement; the
           element itself is given. See area_lentresult.

  viewwrite a write through a view (#2403, #2404, #2405): a view of a part
           of an element read after the part, or the element, was assigned
           through a writable view of the list (E0370 on every build), a
           write through a read-only view (E0235 on every build), and the
           near misses, which are exact. See area_viewwrite.

  viewtask a task that changes what a view is a view of (#2843): the block
           of a `spawn` changes a list or a String the function holds a
           view of (E0370 on every build, at the `spawn` and again at the
           `await` of its handle), or calls a function that changes a
           global, or a function that is called starts such a task (E0377
           on every build), and the near misses, which are exact. See
           area_viewtask.

  viewenum a view kept as the payload of an enum (#2615): the declaration
           of an enum with a view payload, and a value of a generic enum
           whose type argument is a view, are E0369 on every build, and
           the near misses (positions, a copy, a function that takes a
           view, a list of the enum's own) are exact. See area_viewenum.

  viewlambda a lambda held to the view rules of a signature (#2640): a view
           inside its parameter or result type, a returned view with two
           sources or that does not come from its one source (a local, a
           view borrowed from the function around it, alone or joined with
           the parameter) are E0369 on every build, wherever the lambda is
           written, and the near misses are exact. See area_viewlambda.

  viewglobal the initializer of a global is held to the view rules as a
           function body is (#2639): a lambda written in it (bound to a
           `val` or a `var`, an element of a list, a field, the result of
           a lambda, an argument of a call) and a call written in it, and
           a function that holds a view or loops while it calls a global
           `val` bound to a lambda. A view kept in a container (E0369) and
           a view read after a change by name (E0370) are errors of every
           build; a change made by a callee is E0377 with the checker, and
           the run reads freed memory or stops; the near misses are exact.
           See area_viewglobal.

  elemwrite an element changed under the `for` loop that reads it (#1538).
           The loop variable is the element as it sits in the list, so the
           string, the list or the handle in it is the one the list owns.
           The elements are strings, optional strings, objects that own a
           string and two lists, enums with a string payload or `shared`
           handles; the list is a local, a global, a field or an array of
           fixed size; the change assigns every element (`=`, `set`,
           `+=`), a string or a list stored in one, or grows a list stored
           in one; it is written in the body of the loop (an error of
           every build), or made by a function, two functions, a method of
           the element, a function given the element for a `var`
           parameter, or a lambda a callee runs (an error with the
           checker). The body then reads the loop variable, which reads
           freed memory under valgrind. Near misses, which are exact: the
           twin list is changed, the change comes after the loop, it is of
           a number stored in the element or behind a list stored in it,
           the loop is over a copy or over indices; drawn only when
           PF_BORROW_AREAS names it.

The oracle is pf_borrow.classify. Two things are added to what a run can
tell (see `settle`):
  - a program the generator built so that a rule is broken on every run
    where no run-time check looks (a pointer to a local stored in a global or
    a `shared` object and never read, a data race) sets `g.must`; when every
    function is then `verified` the outcome is `missed`, which fails;
  - a known gap that rejects correct code (`KNOWN_REJECTS`) turns a
    `false_reject` into `known_gap`, by name, as the gaps of KNOWN_GAPS do
    for disagreements.

Areas of the issue that are not generated, and why, are listed in
NOT_GENERATED at the end.
"""
import re
import random

from pf_borrow import Body

# The stop of a part with a `drop` block, a `nocopy` object, a lock or a
# channel that would be released where a lent value lies (#2320, #2390).
LENT_GUARD_STOP = 'a part of a value that is in use was released'
# The stop of an object declared `nocopy` (a StringBuilder is one) that is
# changed where it lies while a call reads a copy of the value it is in
# (#2391, #2420).
LENT_CHANGE_STOP = 'an object that is in use was changed'
# The stop of a view that is read after a function value, or a change through
# another parameter, freed or moved what it reads (#2963, #3001).
VIEW_PIN_STOP = 'value changed while a view of it is in use'

# ------------------------------------------------------------------ declarations

DECLS = {
    'Holder': '''object Holder[T] {
    var p: ?*T
    init() {
        self.p = null
    }
    func set(q: *T) {
        self.p = q
    }
}''',
    'hset': 'func hset[T](var h: Holder[T], q: *T) {\n    h.p = q\n}',
    'Bag': '''object Bag[T] {
    var ps: [*T]
    init() {
        self.ps = []
    }
    func add(p: *T) {
        self.ps.push(p)
    }
    readonly func sum(f: func(*T) -> Int) -> Int {
        var n = 0
        for p in self.ps {
            n += f(p)
        }
        return n
    }
}''',
    'Ref': 'enum Ref {\n    Some(*Cell),\n    None,\n}',
    'Opt': 'enum Opt[T] {\n    Some(T),\n    None,\n}',
    'gcell': 'val gcell = Cell(0)',
    'Inner': '''object Inner {
    var p: ?*Cell
    init() {
        self.p = null
    }
}''',
    'Outer': '''object Outer {
    var inn: Inner
    var n: Int
    init() {
        self.inn = Inner()
        self.n = 0
    }
    static func make() -> Outer {
        return Outer()
    }
}''',
    'patchInner': '''patch object Inner {
    func put(q: *Cell) {
        self.p = q
    }
    readonly func peek() -> Int {
        val q = self.p
        if q != null {
            return q.v
        }
        return -1
    }
}''',
    'iset': 'func iset(var i: Inner, q: *Cell) {\n    i.p = q\n}',
    'Src': '''interface Src {
    readonly func get() -> Int
}

object PSrc impl Src {
    val p: *Cell
    readonly func get() -> Int {
        return self.p.v
    }
}

object KSrc impl Src {
    val k: Int
    readonly func get() -> Int {
        return self.k
    }
}''',
    'zero': 'func zero() -> Int {\n    return 0\n}',
    'mkf': 'func mkf(p: *Cell) -> func() -> Int {\n    return func() -> Int {\n        return p.v\n    }\n}',
    'Keeper': '''object Keeper {
    var cb: func() -> Int
    init() {
        self.cb = zero
    }
    func install(f: func() -> Int) {
        self.cb = f
    }
    readonly func run() -> Int {
        return self.cb()
    }
}''',
    'idg': 'func idg[T](p: *T) -> *T {\n    return p\n}',
    'swap2': 'func swap2(a: *Cell, b: *Cell) -> (*Cell, *Cell) {\n    return (b, a)\n}',
    'via_tuple': 'func via_tuple(a: *Cell) -> *Cell {\n    val (x, y) = swap2(a, gcell)\n    return y\n}',
    'via_rec': 'func via_rec(a: *Cell, n: Int) -> *Cell {\n    if n <= 0 {\n        return a\n    }\n'
               '    return via_rec(a, n - 1)\n}',
    'via_opt': 'func via_opt(a: *Cell) -> *Cell {\n    val o: Opt[*Cell] = Opt.Some(a)\n    match o {\n'
               '        Opt.Some(p) -> return p\n        Opt.None -> return gcell\n    }\n    return gcell\n}',
}

# what each declaration needs first
DECL_DEPS = {'hset': ('Holder',), 'patchInner': ('Inner',), 'Outer': ('Inner',),
             'iset': ('Inner',), 'Keeper': ('zero',), 'via_tuple': ('swap2', 'gcell'),
             'via_opt': ('Opt', 'gcell')}


def decl(g, *names):
    for n in names:
        for d in DECL_DEPS.get(n, ()):
            decl(g, d)
        text = DECLS[n]
        if text not in g.tops:
            g.tops.append(text)


def top(g, text):
    if text not in g.tops:
        g.tops.append(text)


def ind(text, n=1):
    return text.replace('\n', '\n' + '    ' * n)


# ------------------------------------------------------------------ holders
#
# A holder is a place that can keep a `*Cell`. Each has a type, an initial
# value, direct stores (`{H}` the holder, `{P}` the place), the body of a
# helper that stores through a `var` parameter `h` (`q` the pointer), the
# body of a reader of a value parameter `h`, and whether a store replaces
# what the holder kept (a live pointer stored after a stale one hides it).

HOLDERS = {
    'gen': dict(decls=('Holder', 'hset'), type='Holder[Cell]', init='Holder[Cell]()',
                stores=('{H}.set({P})', '{H}.p = {P}', 'hset({H}, {P})'),
                keep='h.set(q)', replaces=True,
                read='val q = h.p\nif q != null {\n    return q.v\n}\nreturn -1'),
    'bag': dict(decls=('Bag',), type='Bag[Cell]', init='Bag[Cell]()',
                stores=('{H}.add({P})',), keep='h.add(q)', replaces=False,
                read='return h.sum(func(p: *Cell) -> Int {\n    return p.v\n})',
                read2='var n = 0\nfor p in h.ps {\n    n += p.v\n}\nreturn n'),
    'map': dict(decls=(), type='Map[Int, *Cell]', init='Map[Int, *Cell]()',
                stores=('{H}.put(1, {P})',), keep='h.put(1, q)', replaces=True,
                read='var n = 0\nfor (k, p) in h {\n    n += p.v\n}\nreturn n',
                read2='if h.has(1) {\n    return h.get(1).v\n}\nreturn -1'),
    'enum': dict(decls=('Ref',), type='Ref', init='Ref.None',
                 stores=('{H} = Ref.Some({P})',), keep='h = Ref.Some(q)', replaces=True,
                 read='match h {\n    Ref.Some(p) -> return p.v\n    Ref.None -> return -1\n}\nreturn 0'),
    'opt': dict(decls=('Opt',), type='Opt[*Cell]', init='Opt.None',
                stores=('{H} = Opt.Some({P})',), keep='h = Opt.Some(q)', replaces=True,
                read='match h {\n    Opt.Some(p) -> {\n        val n = p.v\n        return n\n    }\n'
                     '    Opt.None -> return -1\n}\nreturn 0'),
    'tuple': dict(decls=('gcell',), type='(*Cell, Int)', init='(gcell, 0)',
                  stores=('{H} = ({P}, 1)',), keep='h = (q, 1)', replaces=True,
                  read='val (p, n) = h\nreturn p.v + n'),
    'nested': dict(decls=('Outer', 'patchInner', 'iset'), type='Outer', init='Outer.make()',
                   stores=('{H}.inn.p = {P}', '{H}.inn.put({P})', 'iset({H}.inn, {P})'),
                   keep='h.inn.put(q)', replaces=True,
                   read='return h.inn.peek()',
                   read2='val q = h.inn.p\nif q != null {\n    return q.v\n}\nreturn -1'),
    'iface': dict(decls=('Src',), type='Src', init='KSrc(0)',
                  stores=('{H} = PSrc({P})',), keep='h = PSrc(q)', replaces=True,
                  read='return h.get()'),
    'ilist': dict(decls=('Src',), type='[Src]', init='[]',
                  stores=('{H}.push(PSrc({P}))',), keep='h.push(PSrc(q))', replaces=False,
                  read='var n = 0\nfor s in h {\n    n += s.get()\n}\nreturn n'),
    'clo': dict(decls=('zero', 'mkf'), type='func() -> Int', init='zero',
                stores=('{H} = mkf({P})',), keep='h = mkf(q)', replaces=True,
                read='return h()'),
    'keeper': dict(decls=('Keeper', 'mkf'), type='Keeper', init='Keeper()',
                   stores=('{H}.install(mkf({P}))', '{H}.cb = mkf({P})'),
                   keep='h.install(mkf(q))', replaces=True,
                   read='return h.run()'),
}


class Holder:
    def __init__(self, g, kind, name='h'):
        self.g = g
        self.kind = kind
        self.spec = HOLDERS[kind]
        self.name = name
        decl(g, *self.spec['decls'])

    @property
    def type(self):
        return self.spec['type']

    def decl(self, b):
        b.line(f'var {self.name}: {self.type} = {self.spec["init"]}')

    def keeper_fn(self, depth=0):
        """A helper that stores `q` in its `var` parameter: directly, through
        a chain of `depth` more helpers, or through (mutual) recursion."""
        g, k = self.g, self.kind
        base = f'keep_{k}'
        top(g, f'func {base}(var h: {self.type}, q: *Cell) {{\n    {ind(self.spec["keep"])}\n}}')
        if depth == 0:
            return base
        shape = g.pick('chain', 'chain', 'rec', 'mutual')
        g.tag(f'keep_{shape}')
        if shape == 'chain':
            prev = base
            for i in range(1, depth + 1):
                name = f'{base}_{i}'
                top(g, f'func {name}(var h: {self.type}, q: *Cell) {{\n    {prev}(h, q)\n}}')
                prev = name
            return prev
        if shape == 'rec':
            name = f'{base}_rec'
            top(g, f'func {name}(var h: {self.type}, q: *Cell, n: Int) {{\n    if n <= 0 {{\n'
                   f'        {base}(h, q)\n        return\n    }}\n    {name}(h, q, n - 1)\n}}')
            return f'{name}@{depth}'
        a, c = f'{base}_ma', f'{base}_mb'
        top(g, f'func {a}(var h: {self.type}, q: *Cell, n: Int) {{\n    if n <= 0 {{\n'
               f'        {base}(h, q)\n        return\n    }}\n    {c}(h, q, n - 1)\n}}')
        top(g, f'func {c}(var h: {self.type}, q: *Cell, n: Int) {{\n    {a}(h, q, n - 1)\n}}')
        return f'{a}@{depth}'

    def call_store(self, place, depth=0):
        fn = self.keeper_fn(depth)
        if '@' in fn:
            fn, d = fn.split('@')
            return f'{fn}({self.name}, {place}, {d})'
        return f'{fn}({self.name}, {place})'

    def store(self, b, place, call_only=False):
        """Carry a pointer to `place` into the holder. A list element or a
        narrowed `var` may only be a call argument."""
        g = self.g
        depth = g.pick(0, 0, 0, 1, 2, 3)
        if call_only or g.chance(0.35):
            b.line(self.call_store(place, depth))
            return 'call'
        st = g.pick(*self.spec['stores'])
        b.line(st.format(H=self.name, P=self.through(place)))
        # a method or a function stores; an assignment replaces
        return 'direct' if st.startswith('{H} =') or st.startswith('{H}.p =') or \
            st.startswith('{H}.inn.p =') or st.startswith('{H}.cb =') else 'call'

    def through(self, place):
        """The place, or a pointer to it handed through functions."""
        g = self.g
        r = g.rng.random()
        if r < 0.55:
            return place
        how = g.pick('idg', 'via_tuple', 'via_rec', 'via_opt')
        decl(g, how)
        g.tag(how)
        if how == 'via_rec':
            return f'via_rec({place}, {g.pick(0, 1, 3)})'
        return f'{how}({place})'

    def reader(self):
        g, k = self.g, self.kind
        body = self.spec['read']
        name = f'read_{k}'
        if 'read2' in self.spec and g.chance(0.5):
            body = self.spec['read2']
            name = f'read2_{k}'
        top(g, f'func {name}(h: {self.type}) -> Int {{\n    {ind(body)}\n}}')
        if g.chance(0.25):
            # a deeper chain of readers
            top(g, f'func {name}_c(h: {self.type}) -> Int {{\n    return {name}(h) + 0\n}}')
            name += '_c'
        return name

    def expr(self):
        return f'{self.reader()}({self.name})'


def use(g, b, e, how=None, task_ok=True):
    """A statement that reads expression e: here, under a condition, in a
    task or in a deferred print."""
    how = how or g.pick('here', 'here', 'cond', 'task', 'defer')
    if how == 'task' and not task_ok:
        how = 'here'
    g.tag('use_' + how)
    if how == 'cond':
        b.open(f'if cond({g.k()})')
        b.line(f'println("{{{e}}}")')
        b.close()
    elif how == 'task':
        b.line(f'val t = spawn("u") {{\n    return {e}\n}}')
        b.line('println("{await t}")')
    elif how == 'defer':
        b.line(f'defer println("{{{e}}}")')
    else:
        b.line(f'println("{{{e}}}")')


# ------------------------------------------------------------------ storage

def area_lang(g):
    """A pointer to storage of one kind carried into a holder built from the
    type system, and read before or after the storage ended."""
    g.family = 'lang'
    storage = g.pick('block', 'block', 'loop', 'heap', 'arena', 'arena', 'shared', 'shared',
                     'elem', 'narrow', 'frame', 'cell')
    kind = g.pick(*HOLDERS)
    # (a closure holding a pointer may not reach a task: E0379)
    h = Holder(g, kind)
    b = Body()
    g.tag(storage, kind)
    late = g.chance(0.6)
    ended = True        # the storage really ends before the late read
    repaired = False    # a live pointer replaced the stale one before the read
    n = g.rng.randrange(1, 99)
    task_ok = kind not in ('clo', 'keeper', 'iface', 'ilist')
    h.decl(b)
    if storage == 'block':
        b.open(g.pick('', f'if cond({g.k()})', 'if true').strip())
        b.line(f'val c = Cell({n})')
        h.store(b, 'c')
        if not late or g.chance(0.3):
            use(g, b, h.expr(), 'here')
        b.close()
    elif storage == 'loop':
        b.open(f'for i in range({g.pick(1, 2, 3)})')
        if late:
            use(g, b, h.expr(), g.pick('here', 'cond'))
        b.line('val c = Cell(i + 1)')
        h.store(b, 'c')
        if not late:
            use(g, b, h.expr(), 'here')
        b.close()
    elif storage == 'heap':
        b.line(f'val c = heap Cell({n})')
        h.store(b, 'c')
        if not late:
            use(g, b, h.expr(), 'here')
        if g.chance(0.2):
            # a near miss: another heap value is freed
            b.line('val d = heap Cell(2)')
            g.guarded(b, 'free d', closure=False)
            ended = False
            g.tag('near_free')
            if late:
                use(g, b, h.expr(), g.pick('here', 'cond'))
            b.line('free c')
            late = False
        else:
            g.guarded(b, 'free c', closure=False)
    elif storage == 'arena':
        b.line('val a = Arena(4096)')
        end = g.pick('reset', 'restore', 'restore', 'wipe', 'closure')
        g.tag(end)
        if end == 'restore':
            near = g.chance(0.4)
            if near:
                # the save point is taken after the value: restore keeps it
                b.line(f'val c = heap(in: a) Cell({n})')
                b.line('val m = a.save()')
                b.line('val d = heap(in: a) Cell(1)')
                ended = False
                g.tag('near_restore')
            else:
                b.line('val m = a.save()')
                b.line(f'val c = heap(in: a) Cell({n})')
            h.store(b, 'c')
            if not late:
                use(g, b, h.expr(), 'here')
            g.guarded(b, 'a.restore(m)')
        else:
            b.line(f'val c = heap(in: a) Cell({n})')
            h.store(b, 'c')
            if not late:
                use(g, b, h.expr(), 'here')
            if end == 'reset':
                g.guarded(b, 'a.reset()')
            elif end == 'wipe':
                g.guarded(b, f'{g.need("wipe")}(a)')
            else:
                # the closure that resets held by a `val`, by a field of a
                # local object or by a list literal read at an index; a
                # near miss calls another element or replaces the field
                via = g.pick('val', 'val', 'field', 'list')
                g.tag('clo_' + via)
                if via == 'val':
                    b.line('val r = func() {\n    a.reset()\n}')
                    g.guarded(b, g.pick('r()', f'{g.need("apply")}(r)'))
                elif via == 'field':
                    top(g, 'object Runner {\n    var cb: func() -> Void\n'
                           '    init(f: func() -> Void) {\n        self.cb = f\n    }\n}')
                    near = g.chance(0.3)
                    kw = 'var' if near else 'val'
                    b.line(f'{kw} run = Runner(func() {{\n    a.reset()\n}})')
                    if near:
                        b.line('run.cb = func() {}')
                        ended = False
                        g.tag('near_field')
                    g.guarded(b, 'run.cb()', closure=False)
                else:
                    b.line('val fs = [func() {}, func() {\n    a.reset()\n}]')
                    k = g.pick(0, 1, 1)
                    if k == 0:
                        ended = False
                        g.tag('near_element')
                    g.guarded(b, f'fs[{k}]()', closure=False)
    elif storage == 'shared':
        how = g.pick('assign', 'scope', 'second', 'second_both', 'listed')
        g.tag('sh_' + how)
        if how == 'scope':
            b.open('')
            b.line(f'val s = shared Pair(Cell({n}))')
            h.store(b, 's.c')
            if not late:
                use(g, b, h.expr(), 'here')
            b.close()
        else:
            b.line(f'var s = shared Pair(Cell({n}))')
            if how == 'second':
                # a second local handle keeps the object: a near miss
                b.line('val s2 = s')
                ended = False
            elif how == 'second_both':
                b.line('var s2 = s')
            elif how == 'listed':
                # a handle kept in a list keeps the object: a near miss
                b.line('var hs: [shared Pair] = []')
                b.line('hs.push(s)')
                ended = False
            h.store(b, 's.c')
            if not late:
                use(g, b, h.expr(), 'here')
            b.line('s = shared Pair(Cell(0))')
            if how == 'second_both':
                b.line('s2 = shared Pair(Cell(0))')
            if how == 'second':
                b.line('println("{s2.c.v}")')
    elif storage == 'elem':
        b.line(f'var xs: [Cell] = [Cell({n}), Cell(2)]')
        h.store(b, f'xs[{g.pick(0, 1)}]', call_only=True)
        late = True
    elif storage == 'narrow':
        b.line(f'var oc: Cell? = Cell({n})')
        b.open('if oc != null')
        h.store(b, 'oc', call_only=True)
        b.close()
        end = g.pick('null', 'other', 'none')
        g.tag('narrow_' + end)
        if end == 'null':
            b.line('oc = null')
        elif end == 'other':
            b.line('oc = Cell(7)')
        else:
            ended = False
        late = True
    elif storage == 'frame':
        fb = Body()
        fb.line(f'val c = Cell({n})')
        h.name = 'x'
        h.store(fb, 'c')
        h.name = 'h'
        top(g, f'func mk(var x: {h.type}) {{\n' + '\n'.join(fb.lines) + '\n}')
        b.line('mk(h)')
        late = g.chance(0.6)
    elif storage == 'cell':
        # a pointer to a captured `var`: its cell lives while a closure that
        # shares it is kept
        keep = g.chance(0.5)
        # the closure kept by a function variable, or by a local list of
        # the outer block (kept: the cell outlives the block) or of the
        # inner one (the cell ends with it), or by a field of a local
        # object of the inner block
        where = g.pick('fn', 'fn', 'list', 'list_inner', 'field_inner')
        g.tag('cell_' + where)
        lam = 'func() -> Int {\n    return c.v\n}'
        if where == 'fn':
            b.line('var f: func() -> Int = zero')
            decl(g, 'zero')
        elif where == 'list':
            b.line('var fs: [func() -> Int] = []')
        b.open('')
        b.line(f'var c = Cell({n})')
        if where == 'fn':
            b.line(f'val g = {lam}')
            if keep:
                b.line('f = g')
        elif where == 'list':
            if keep:
                b.line(f'fs.push({lam})')
        elif where == 'list_inner':
            b.line(f'val fs = [{lam}]')
            b.line('println("{fs[0]()}")')
        else:
            top(g, 'object Keep {\n    val f: func() -> Int\n}')
            b.line(f'val k = Keep({lam})')
            b.line('println("{k.f()}")')
        if keep and where in ('fn', 'list'):
            ended = False
            g.tag('cell_kept')
        h.store(b, 'c')
        if not late:
            use(g, b, h.expr(), 'here')
        b.close()
        if where == 'fn':
            b.line('println("{f()}")')
        elif where == 'list' and keep:
            b.line('println("{fs[0]()}")')
    if late and storage not in ('elem', 'narrow', 'frame') and ended and g.chance(0.15) \
            and h.spec['replaces'] and storage != 'loop':
        # a near miss: a live pointer replaces the stale one first
        decl(g, 'gcell')
        repaired = True
        g.tag('repair_' + h.store(b, 'gcell'))
    if late:
        use(g, b, h.expr(), task_ok=task_ok)
    if storage in ('frame',):
        unsafe = True
    elif storage in ('elem', 'narrow'):
        unsafe = ended and not repaired
    elif storage == 'loop':
        unsafe = True
    else:
        unsafe = late and ended and not repaired
    g.safe = not unsafe
    return b


# ------------------------------------------------------------------ iteration

# A structure of each kind: its type, a statement that makes it (`{L}` its
# name), what a loop over it binds, its removals and near misses
STRUCTS = {
    'list': dict(type='[Cell]', make='var {L}: [Cell] = [Cell(1), Cell(2), Cell(3)]',
                 gmake='var {L}: [Cell] = [Cell(1), Cell(2), Cell(3)]',
                 loop='for x in {L}', hit='x.v == {i}',
                 muts=('{L}.clear()', '{L}.pop()', '{L}.remove(0)',
                       'for i in range(64) {{\n    {L}.push(Cell(i))\n}}'),
                 near=('{L}[0] = Cell(9)',)),
    'soa': dict(type='[Cell, layout: soa]',
                make='var {L}: [Cell, layout: soa] = [Cell(1), Cell(2), Cell(3)]',
                gmake='var {L}: [Cell, layout: soa] = [Cell(1), Cell(2), Cell(3)]',
                loop='for x in {L}', hit='x.v == {i}',
                muts=('{L}.clear()', '{L}.pop()', '{L}.remove(0)',
                      'for i in range(64) {{\n    {L}.push(Cell(i))\n}}'),
                near=('{L}[1] = Cell(8)',)),
    'shared': dict(type='shared [Cell]', make='val {L}: shared [Cell] = shared [Cell(1), Cell(2), Cell(3)]',
                   gmake='val {L}: shared [Cell] = shared [Cell(1), Cell(2), Cell(3)]',
                   loop='for x in {L}', hit='x.v == {i}',
                   muts=('{L}.clear()', '{L}.pop()', '{L}.remove(0)',
                         'for i in range(64) {{\n    {L}.push(Cell(i))\n}}'),
                   near=('{L}[0] = Cell(9)',)),
    'map': dict(type='Map[Int, Int]', make='var {L} = Map[Int, Int]()',
                gmake='var {L} = Map[Int, Int]()',
                fill='for i in range(5) {{\n    {L}.put(i + 1, i + 1)\n}}',
                loop='for (k, x) in {L}', hit='k == {i}',
                muts=('{L}.clear()', '{L}.remove({i})', '{L}.remove(1)'),
                near=('{L}.put({i}, 9)',)),
    'set': dict(type='Set[Int]', make='var {L} = Set[Int]()', gmake='var {L} = Set[Int]()',
                fill='for i in range(5) {{\n    {L}.add(i + 1)\n}}',
                loop='for x in {L}', hit='x == {i}',
                muts=('{L}.clear()', '{L}.remove({i})', '{L}.remove(1)'),
                near=('{L}.add({i})',)),
}

ITER_DECLS = {
    'each_l': 'func each_l(xs: [Cell], f: func(Int) -> Void) {\n    for x in xs {\n        f(x.v)\n    }\n}',
    'each_m': 'func each_m(m: Map[Int, Int], f: func(Int) -> Void) {\n    for (k, v) in m {\n        f(k)\n'
              '    }\n}',
    'each_s': 'func each_s(s: Set[Int], f: func(Int) -> Void) {\n    for x in s {\n        f(x)\n    }\n}',
    'each_sh': 'func each_sh(xs: shared [Cell], f: func(Int) -> Void) {\n    for x in xs {\n        f(x.v)\n'
               '    }\n}',
    'visit': 'patch object Cell {\n    readonly func visit(f: func() -> Void) -> Int {\n        f()\n'
             '        return self.v\n    }\n}',
    'Poker': 'interface Poker {\n    readonly func poke()\n}',
    'apply': 'func apply_a(f: func() -> Void) {\n    f()\n}',
}


def iter_decl(g, name):
    top(g, ITER_DECLS[name])


def area_iter(g):
    """A list (plain, soa, `shared`), a map or a set changed while a `for`
    loop, a callee's loop, a lent element or a method of an element holds
    it: directly in a closure, through a named function, a `var` parameter
    helper (generic or not), a method of its owner, an interface method or a
    chain of calls. Near misses change another structure, write an element
    in place, put a key that is there or iterate a copy."""
    g.family = 'iter2'
    kind = g.pick('list', 'soa', 'shared', 'map', 'map', 'set', 'set')
    sp = STRUCTS[kind]
    where = g.pick('local', 'local', 'global', 'field')
    b = Body()
    i = g.pick(1, 2, 3)
    if where == 'local':
        L = 'xs'
        b.line(sp['make'].format(L=L))
    elif where == 'global':
        L = 'gxs'
        top(g, sp['gmake'].format(L=L))
    else:
        L = 'o.xs'
        init = sp['make'].split('= ', 1)[1]
        top(g, f'object Owner {{\n    var xs: {sp["type"]}\n    init() {{\n        self.xs = {init}\n'
               f'    }}\n    func wipe() {{\n        {ind(sp["muts"][0].format(L="self.xs", i=i), 2)}\n    }}\n}}')
        b.line('var o = Owner()')
    if 'fill' in sp:
        b.line(sp['fill'].format(L=L))
    near = g.chance(0.25)
    other = not near and g.chance(0.12)
    mut = g.pick(*(sp['near'] if near else sp['muts'])).format(L=L, i=i)
    target = L
    if other:
        # a near miss: the change is to another structure of the same kind
        b.line(sp['make'].format(L='ys'))
        if 'fill' in sp:
            b.line(sp['fill'].format(L='ys'))
        mut = g.pick(*sp['muts']).format(L='ys', i=i)
        target = 'ys'
    if (kind == 'shared' or where == 'local') and mut.startswith(f'{L} ='):
        mut = sp['muts'][0].format(L=L, i=i)
    route = g.pick('lam', 'lam', 'named', 'varp', 'generic', 'method', 'iface', 'chain')
    if route in ('named', 'chain', 'iface') and target != 'gxs':
        route = 'lam'
    if route == 'method' and not (where == 'field' and target == L):
        route = 'lam'
    if route == 'generic' and kind not in ('list', 'soa'):
        route = 'varp'
    if route == 'varp' and (kind == 'shared' or target == 'o.xs' and g.chance(0.5)):
        route = 'lam'
    g.tag(kind, where, route, 'near' if near else 'other' if other else 'mut')
    # the statement that changes the structure, through the route
    guard = g.chance(0.25)
    stmt = route_stmt(g, route, mut, target, kind, sp, i)
    if guard:
        stmt = f'if cond({g.k()}) {{\n    {ind(stmt)}\n}}'
    form = g.pick('for', 'for', 'callee', 'elem', 'emethod', 'nested', 'copy')
    if form in ('elem', 'emethod') and kind not in ('list', 'soa'):
        form = 'for'
    if form == 'callee' and kind == 'soa':
        form = 'for'
    g.tag(form)
    lam = f'func() {{\n    {ind(stmt)}\n}}'
    if form == 'for' or form == 'copy':
        src = L + '.copy()' if form == 'copy' and kind != 'shared' else L
        if form == 'copy' and kind == 'shared':
            form = 'for'
        if form == 'for' and where == 'field' and kind == 'list' and g.chance(0.4):
            # the list reached through a `var` pointer field of a `val`
            # reader (or of a `var` one whose method points it elsewhere:
            # the field's list is then not known, and nothing is reported)
            g.tag('ptrfield')
            if g.chance(0.3):
                g.tag('retarget')
                top(g, 'object Cursor {\n    var source: *Owner\n    init(p: *Owner) {\n'
                       '        self.source = p\n    }\n    func point(p: *Owner) {\n'
                       '        self.source = p\n    }\n}')
                b.line('var rd = Cursor(o)')
                b.line('rd.point(o)')
            else:
                top(g, 'object Reader {\n    var source: *Owner\n    init(p: *Owner) {\n'
                       '        self.source = p\n    }\n}')
                b.line('val rd = Reader(o)')
            src = 'rd.source.xs'
        b.open(sp['loop'].format(L=src))
        b.open('if ' + sp['hit'].format(i=i))
        b.line(stmt)
        b.close()
        b.close()
    elif form == 'nested':
        b.open(sp['loop'].format(L=L))
        b.open('for j in range(2)')
        b.open('if j == 1 and ' + sp['hit'].format(i=i))
        b.line(stmt)
        b.close()
        b.close()
        b.close()
    elif form == 'callee':
        name = {'list': 'each_l', 'map': 'each_m', 'set': 'each_s', 'shared': 'each_sh'}[kind]
        iter_decl(g, name)
        b.line(f'{name}({L}, func(n: Int) {{\n    if n == {i} {{\n        {ind(stmt, 2)}\n    }}\n}})')
    elif form == 'elem':
        g.need('hold')
        b.line(f'val r = hold({L}[{g.pick(0, 1)}], {lam})')
        b.line('println("{r}")')
    elif form == 'emethod':
        iter_decl(g, 'visit')
        b.line(f'val r = {L}[{g.pick(0, 1)}].visit({lam})')
        b.line('println("{r}")')
    b.line(f'println("{{{L}.len()}}")')
    breaks = not near and not other and form != 'copy'
    g.safe = not breaks and route != 'iface'
    # a change that surely runs while the structure is held breaks B3 on
    # every run, also where no run-time check looks (a set)
    g.must = breaks and not guard and route != 'iface' and \
        not (form == 'elem' and kind != 'list' and kind != 'soa')
    return b


def route_stmt(g, route, mut, target, kind, sp, i):
    """A statement that makes the change `mut` to `target` through `route`."""
    if route == 'lam':
        how = g.pick('apply', 'apply2', 'direct')
        if how == 'direct':
            iter_decl(g, 'apply')
            return f'apply_a(func() {{\n    {ind(mut)}\n}})'
        g.need(how)
        return f'{how}(func() {{\n    {ind(mut)}\n}})'
    if route == 'named':
        top(g, f'func mutate() {{\n    {ind(mut)}\n}}')
        return g.pick('mutate()', f'{g.need("apply")}(mutate)')
    if route == 'chain':
        top(g, f'func mutate() {{\n    {ind(mut)}\n}}')
        depth = g.pick(1, 2, 3)
        prev = 'mutate'
        for d in range(1, depth + 1):
            top(g, f'func mutate_{d}() {{\n    {prev}()\n}}')
            prev = f'mutate_{d}'
        if g.chance(0.3):
            top(g, 'func mutate_rec(n: Int) {\n    if n <= 0 {\n        mutate()\n        return\n    }\n'
                   '    mutate_rec(n - 1)\n}')
            return f'mutate_rec({g.pick(0, 2)})'
        return f'{prev}()'
    if route in ('varp', 'generic'):
        pmut = mut.replace(target + '.', 'xs.').replace(target + '[', 'xs[')
        if route == 'generic':
            pmut = pmut.replace('Cell(i)', 'xs[0]').replace('Cell(9)', 'xs[1]').replace('Cell(8)', 'xs[0]')
            top(g, f'func change[T](var xs: [T]) {{\n    {ind(pmut)}\n}}')
            return f'change({target})'
        top(g, f'func change(var xs: {sp["type"]}) {{\n    {ind(pmut)}\n}}')
        return f'change({target})'
    if route == 'method':
        if mut == sp['muts'][0].format(L=target, i=i):
            return 'o.wipe()'
        iter_decl(g, 'apply')
        return f'apply_a(func() {{\n    {ind(mut)}\n}})'
    if route == 'iface':
        iter_decl(g, 'Poker')
        top(g, f'object Wiper impl Poker {{\n    val n: Int\n    readonly func poke() {{\n        {ind(mut, 2)}\n'
               f'    }}\n}}')
        top(g, 'object Nop impl Poker {\n    val n: Int\n    readonly func poke() {\n        val k = self.n + 1\n'
               '    }\n}')
        g.tops.append(f'val gpoke: Poker = {g.pick("Wiper(1)", "Nop(2)")}')
        return 'gpoke.poke()'
    raise ValueError(route)


# ------------------------------------------------------------------ tasks (B7)

CONC_DECLS = {
    'Counter': 'object Counter {\n    var n: Int\n    init() {\n        self.n = 0\n    }\n'
               '    func bump() {\n        self.n = self.n + 1\n    }\n}',
    'Frozen': 'threadsafe object Frozen {\n    val n: Int\n}',
    'run_ts': 'func run_ts[T: ThreadSafe](x: T, f: func(T) -> Int) -> Int {\n    val t = spawn("ts") {\n'
              '        return f(x)\n    }\n    val r = await t\n    return r\n}',
    'Job': 'threadsafe interface Job {\n    readonly func run() -> Int\n}\n\n'
           'threadsafe object Count impl Job {\n    val n: Int\n    readonly func run() -> Int {\n'
           '        return self.n\n    }\n}',
    'invoke': 'func invoke(job: threadsafe func() -> Int) -> Int {\n    val t = spawn("inv") {\n'
              '        return job()\n    }\n    val r = await t\n    return r\n}',
}


def conc_decl(g, *names):
    for n in names:
        top(g, CONC_DECLS[n])


def area_conc(g):
    """What a task shares (B7): a captured `var`, a global written or read
    through a chain of calls, a `shared` object written through one handle
    and used through another, a checked pointer captured or sent on a
    channel, a task started by a helper given the handle (`task(a)`),
    `threadsafe` types, `T: ThreadSafe` and `threadsafe func` arguments,
    locks. Each program either races on every run (`g.must`: no run-time
    check sees a race) or is safe by construction (`g.safe`); a task that
    reads a pointer to a local of a block that ended aborts at run time."""
    g.family = 'conc'
    kind = g.pick('capvar', 'capvar', 'global', 'global', 'sharedw', 'sharedw', 'pointer',
                  'channel', 'helper', 'tsafe', 'locked')
    b = Body()
    g.tag(kind)
    racy = g.chance(0.55)
    safe = not racy
    if kind == 'capvar':
        # the task writes a captured `var` the code around it reads, or the
        # other way round
        b.line(f'var n = {g.rng.randrange(9)}')
        task_writes = g.chance(0.5)
        body = 'n = 7\n    return 1' if task_writes else 'return n + 1'
        b.line(f'val t = spawn("w") {{\n    {body}\n}}')
        if racy:
            b.line('println("{n}")' if task_writes else 'n = 3')
        b.line('println("{await t}")')
        if not racy:
            b.line('println("{n}")' if task_writes else 'n = 3')
        g.tag('task_writes' if task_writes else 'task_reads')
    elif kind == 'global':
        top(g, 'var gcount = 0')
        top(g, 'func bump() {\n    gcount = gcount + 1\n}')
        top(g, 'func peek() -> Int {\n    return gcount\n}')
        depth = g.pick(0, 1, 2)
        prev = 'bump'
        for d in range(1, depth + 1):
            top(g, f'func bump_{d}() {{\n    {prev}()\n}}')
            prev = f'bump_{d}'
        if racy:
            task_body = g.pick(f'{prev}()', 'val x = peek()\n    println("{x}")')
            b.line(f'val t = spawn("w") {{\n    {ind(task_body)}\n    return 0\n}}')
            b.line(f'{prev}()')
            b.line('await t')
        else:
            # only the initializer writes it: free to read; or a lock guards it
            top(g, 'val glock = Mutex(0)')
            how = g.pick('read_only', 'locked')
            if how == 'read_only':
                top(g, 'val gconst = 41')
                b.line('val t = spawn("w") {\n    return gconst + 1\n}')
            else:
                b.line('val t = spawn("w") {\n    val gg = glock.lock()\n    gg.set(gg.get() + 1)\n'
                       '    return 0\n}')
                # the guard is released before the await: held across it,
                # the task could never take the lock
                b.open('if true')
                b.line('val gm = glock.lock()')
                b.line('gm.set(gm.get() + 2)')
                b.close()
            b.line('println("{await t}")')
            g.tag(how)
    elif kind == 'sharedw':
        conc_decl(g, 'Counter')
        b.line('val c = shared Counter()')
        alias = g.chance(0.5)
        if alias:
            b.line('val mine = c')
        other = 'mine' if alias else 'c'
        how = g.pick('field', 'method')
        write = 'c.n = c.n + 1' if how == 'field' else 'c.bump()'
        b.line(f'val t = spawn("w") {{\n    {write}\n    return 0\n}}')
        if racy:
            race = g.pick('write', 'call', 'read')
            g.tag('race_' + race)
            b.line({'write': f'{other}.n = 5', 'call': f'{other}.bump()',
                    'read': f'println("{{{other}.n}}")'}[race])
        b.line('await t')
        if not racy:
            b.line(f'{other}.n = 5')
        b.line(f'println("{{{other}.n}}")')
        g.tag('alias' if alias else 'same', how)
    elif kind == 'pointer':
        # a read-only pointer captured by a task: allowed when the task is
        # surely awaited in its own block
        b.line(f'val c = Cell({g.rng.randrange(1, 99)})')
        b.line('val p: *Cell = c')
        if racy:
            how = g.pick('unawaited', 'cond_await', 'returned')
            g.tag(how)
            if how == 'unawaited':
                b.line('spawn("w") {\n    println("{p.v}")\n}')
            elif how == 'cond_await':
                b.line('val t = spawn("w") {\n    return p.v\n}')
                b.open(f'if cond({g.k()})')
                b.line('println("{await t}")')
                b.close()
            else:
                top(g, 'func start(q: *Cell) -> Task[Int] {\n    val t = spawn("w") {\n'
                       '        return q.v\n    }\n    return t.take()\n}')
                b.line('val t = start(p)')
                b.line('println("{await t}")')
            safe = False
        else:
            b.line('val t = spawn("w") {\n    return p.v\n}')
            b.line('println("{await t}")')
    elif kind == 'channel':
        what = g.pick('pointer', 'frozen', 'shared_reused', 'shared_moved')
        g.tag('ch_' + what)
        if what == 'pointer':
            b.line(f'val item = Cell({g.rng.randrange(1, 99)})')
            b.line('val ch = Channel[*Cell](1)')
            b.line('val t = spawn("r") {\n    val p: *Cell = ch.recv()\n    return p.v + 1\n}')
            b.line('ch.send(item)')
            b.line('println("{await t}")')
            racy = True
        elif what == 'frozen':
            conc_decl(g, 'Frozen')
            b.line('val ch = Channel[Frozen](1)')
            b.line('val t = spawn("r") {\n    val x: Frozen = ch.recv()\n    return x.n\n}')
            b.line('ch.send(Frozen(3))')
            b.line('println("{await t}")')
            racy = False
        else:
            conc_decl(g, 'Counter')
            b.line('val ch = Channel[shared Counter](1)')
            b.line('val t = spawn("r") {\n    val x: shared Counter = ch.recv()\n    x.bump()\n'
                   '    return x.n\n}')
            b.line('val c = shared Counter()')
            b.line('ch.send(c)')
            racy = what == 'shared_reused'
            if racy:
                b.line('c.bump()')
            b.line('println("{await t}")')
        safe = not racy
    elif kind == 'helper':
        # a function given a handle starts the task: `task(a)`
        conc_decl(g, 'Counter')
        top(g, 'func start(c: shared Counter) -> Task[Int] {\n    val t = spawn("w") {\n'
               '        c.bump()\n        return c.n\n    }\n    return t.take()\n}')
        if g.chance(0.4):
            top(g, 'func start2(c: shared Counter) -> Task[Int] {\n    val t = start(c)\n'
                   '    return t.take()\n}')
            fn = 'start2'
        else:
            fn = 'start'
        b.line('val c = shared Counter()')
        b.line(f'val t = {fn}(c)')
        if racy:
            b.line(g.pick('c.bump()', 'c.n = 4'))
        b.line('println("{await t}")')
        b.line('println("{c.n}")')
        # `task(a)` on a handle to an object both threads can write: E0379
        # by the rule even when the caller waits before touching it
        safe = False
    elif kind == 'tsafe':
        how = g.pick('generic', 'iface', 'func', 'generic_bad')
        g.tag(how)
        if how == 'generic':
            conc_decl(g, 'Frozen', 'run_ts')
            b.line('val r = run_ts(Frozen(4), func(x: Frozen) -> Int {\n    return x.n + 1\n})')
            racy = False
        elif how == 'iface':
            conc_decl(g, 'Job')
            b.line('val j: Job = Count(5)')
            b.line('val t = spawn("j") {\n    return j.run()\n}')
            b.line('val r = await t')
            racy = False
        elif how == 'func':
            conc_decl(g, 'invoke')
            b.line('val k = 6')
            b.line('val r = invoke(func() -> Int {\n    return k * 2\n})')
            racy = False
        else:
            # a writable shared object through a generic task: `task(T)`
            conc_decl(g, 'Counter')
            top(g, 'func run_any[T](x: T, f: func(T) -> Int) -> Int {\n    val t = spawn("ts") {\n'
                   '        return f(x)\n    }\n    return 0 + await t\n}')
            b.line('val c = shared Counter()')
            b.line('val r = run_any(c, func(x: shared Counter) -> Int {\n    x.bump()\n'
                   '    return x.n\n})')
            racy = False
        b.line('println("{r}")')
        # `task(T)` with T a writable `shared` object is E0379 by the rule
        safe = how != 'generic_bad'
    elif kind == 'locked':
        # a lock guards what both threads change
        b.line('val m = Mutex(0)')
        b.line('val t = spawn("w") {\n    for i in range(10) {\n        val gg = m.lock()\n'
               '        gg.set(gg.get() + 1)\n    }\n    return 0\n}')
        b.open('for i in range(10)')
        b.line('val gg = m.lock()')
        b.line('gg.set(gg.get() + 1)')
        b.close()
        b.line('await t')
        b.line('println("{m.lock().get()}")')
        racy = False
        safe = True
    g.safe = safe and not racy
    g.must = racy
    return b


# ------------------------------------------------------------------ shapes

def filler(g, n, scoped=True):
    """n statements of scalar code from pf_stmt's generator (declarations,
    loops with break and continue, matches on its enums, defers, calls of
    its functions), to make a function large. Their output is not checked."""
    import pf_stmt
    sg = getattr(g, 'stmt_gen', None)
    if sg is None:
        sg = pf_stmt.Gen(g.rng)
        sg.gen_enums()
        sg.push()
        for i in range(g.rng.randint(1, 3)):
            sg.gen_func(i)
        g.stmt_gen = sg
        for e in sg.enums:
            top(g, '\n'.join(e.lines()))
        for fd, _ in sg.funcs:
            top(g, '\n'.join(fd.lines()))
    if scoped:
        sg.push()
    out = []
    ctx = pf_stmt.Ctx(None)
    for _ in range(n):
        for st in sg.stmt(ctx, 2):
            out.extend(st.lines(''))
    if scoped:
        sg.pop()
    return out


def area_shapes(g):
    """The pointer of `lang` inside the shapes that stress the analysis:
    loops left by `break`, `continue` and an early `return`, `while` loops,
    nested matches, recursion and mutual recursion that pass pointers down
    and back up (safe), and large functions (scalar code from pf_stmt, the
    scenario nested in loops) where the analysis may not finish."""
    g.family = 'shapes'
    shape = g.pick('break', 'continue', 'while', 'early', 'nestmatch', 'deep', 'deep', 'big', 'big')
    g.tag(shape)
    if shape == 'big':
        core = area_lang(g)
        g.family = 'shapes'
        b = Body()
        for ln in filler(g, g.rng.randint(5, 40)):
            b.line(ln)
        wraps = g.rng.randint(0, 4)
        for w in range(wraps):
            b.open(g.pick('for z{0} in range(1)', 'if true', '').format(w).strip())
        # the scenario's own lines, one level deeper per wrapper
        for ln in core.lines:
            b.lines.append('    ' * wraps + ln)
        for w in range(wraps):
            b.close()
        for ln in filler(g, g.rng.randint(5, 40)):
            b.line(ln)
        return b
    if shape == 'deep':
        return deep_safe(g)
    kind = g.pick('gen', 'enum', 'opt', 'tuple', 'nested', 'iface', 'clo')
    if shape == 'nestmatch':
        kind = g.pick('enum', 'opt')
    h = Holder(g, kind)
    g.tag(kind)
    b = Body()
    h.decl(b)
    n, s, x = g.rng.randint(1, 5), g.rng.randint(0, 5), g.rng.randint(0, 5)
    stored = True
    if shape in ('break', 'continue', 'while'):
        if shape == 'while':
            b.line('var i = 0')
            b.open(f'while i < {n}')
        else:
            b.open(f'for i in range({n})')
        for ln in filler(g, g.rng.randint(0, 4)):
            b.line(ln)
        if shape != 'while':
            b.open(f'if i == {x}')
            b.line(shape)
            b.close()
        b.open(f'if i == {s}')
        b.line('val c = Cell(i + 1)')
        h.store(b, 'c')
        use(g, b, h.expr(), 'here')
        b.close()
        if shape == 'while':
            b.line('i += 1')
        b.close()
        if shape == 'break':
            stored = s < n and not (x < n and x <= s)
        elif shape == 'continue':
            stored = s < n and s != x
        else:
            stored = s < n
    elif shape == 'early':
        b.open('')
        b.line(f'val c = Cell({n})')
        h.store(b, 'c')
        b.close()
        if g.chance(0.5):
            b.open(f'if cond({g.k()})')
            b.line('return')
            b.close()
        else:
            b.open(f'for i in range({n})')
            b.open(f'if i == {x}')
            b.line('return')
            b.close()
            b.close()
    else:
        b.open('')
        b.line(f'val c = Cell({n})')
        h.store(b, 'c')
        b.close()
    if shape == 'nestmatch':
        en = 'Ref' if kind == 'enum' else 'Opt'
        b.open(f'match {x} % 3')
        b.line('0 -> println("zero")')
        b.open('else ->')
        b.open('match h')
        b.line(f'{en}.Some(p) -> println("{{p.v}}")')
        b.line(f'{en}.None -> println("none")')
        b.close()
        b.close()
        b.close()
    else:
        use(g, b, h.expr(), g.pick('here', 'defer', 'cond'))
    g.tag('stored' if stored else 'not_stored')
    g.safe = False
    return b


def deep_safe(g):
    """Pointers passed down a recursion (or a mutual recursion) to the
    frames of the callers, and handed back up: every pointer is to storage
    of a caller that is still running. Safe."""
    which = g.pick('walk', 'mutual', 'pick', 'hub')
    g.tag(which)
    b = Body()
    d = g.pick(1, 3, 6)
    if which == 'walk':
        top(g, 'func walk(p: *Cell, n: Int) -> Int {\n    if n <= 0 {\n        return p.v\n    }\n'
               '    val c = Cell(n)\n    return walk(c, n - 1) + p.v\n}')
        b.line(f'val c = Cell({d})')
        b.line(f'println("{{walk(c, {d})}}")')
    elif which == 'mutual':
        top(g, 'func ping(p: *Cell, n: Int) -> Int {\n    if n <= 0 {\n        return p.v\n    }\n'
               '    val c = Cell(n)\n    return pong(c, p, n - 1)\n}')
        top(g, 'func pong(p: *Cell, q: *Cell, n: Int) -> Int {\n    val c = Cell(n + q.v)\n'
               '    return ping(c, n) + p.v\n}')
        b.line(f'val c = Cell({d})')
        b.line(f'println("{{ping(c, {d})}}")')
    elif which == 'pick':
        top(g, 'func pick_rec(a: *Cell, b: *Cell, n: Int) -> *Cell {\n    if n <= 0 {\n'
               '        return a\n    }\n    return pick_rec(b, a, n - 1)\n}')
        b.line('val a = Cell(1)')
        b.line('val c = Cell(2)')
        b.line(f'val q = pick_rec(a, c, {d})')
        b.line('println("{q.v}")')
    else:
        # a hub of the caller filled with a pointer to the caller's own cell
        # by a recursion, read after it returns
        decl(g, 'Holder')
        top(g, 'func fill_h(var h: Holder[Cell], p: *Cell, n: Int) {\n    if n <= 0 {\n'
               '        h.set(p)\n        return\n    }\n    fill_h(h, p, n - 1)\n}')
        top(g, 'func hread(h: Holder[Cell]) -> Int {\n    val q = h.p\n    if q != null {\n'
               '        return q.v\n    }\n    return -1\n}')
        b.line(f'val c = Cell({d})')
        b.line('var h = Holder[Cell]()')
        b.line(f'fill_h(h, c, {d})')
        b.line('println("{hread(h)}")')
    g.safe = True
    return b


# ------------------------------------------------------------------ views

def area_views(g):
    """A view (`View`, `ViewMut`, a slice, `Bytes` of a String) of a list
    that is changed while the view is live, then read (here, in a callee,
    in a `defer`): through a closure, a named function on a global, a
    method, a callee given the closure. The direct changes are `E0370` on
    every build; these are the ones it does not see. Near misses read the
    view before the change, or change another list."""
    g.family = 'views'
    where = g.pick('local', 'global')
    L = 'xs' if where == 'local' else 'gxs'
    b = Body()
    if where == 'local':
        b.line('var xs: [Int] = [1, 2, 3, 4]')
    else:
        top(g, 'var gxs: [Int] = [1, 2, 3, 4]')
    vk = g.pick('view', 'slice', 'mut', 'pass')
    g.tag(where, vk)
    if vk == 'view':
        b.line(f'val vw = {L}.view()')
    elif vk == 'slice':
        b.line(f'val vw = {L}.view().slice(1, 3)')
    elif vk == 'mut':
        b.line(f'val vw = {L}.view_mut()')
    else:
        top(g, 'func mid(v: View[Int]) -> View[Int] {\n    return v.slice(1, v.len())\n}')
        b.line(f'val vw = mid({L})')
    mut = g.pick(f'{L}.clear()', f'{L}.pop()', f'for i in range(64) {{\n    {L}.push(i)\n}}')
    near = g.chance(0.25)
    route = g.pick('lam', 'named', 'named', 'chain')
    if route != 'lam' and where != 'global':
        route = 'lam'
    if near:
        # another list changes; a named function sees only a global one
        if route == 'lam':
            b.line('var ys: [Int] = [5]')
            mut = 'ys.clear()'
        else:
            top(g, 'var gys: [Int] = [5]')
            mut = 'gys.clear()'
    # The changes #2745 and #2771 added. Drawn from a copy of the stream, so
    # the other draws of a seed are the ones they were before. An element
    # of a list of numbers written by a named function ends no storage, so
    # `set_unchecked` is drawn where the change is written under the view.
    side = random.Random()
    side.setstate(g.rng.getstate())
    if side.random() < 0.3:
        changed = L if not near else 'ys' if route == 'lam' else 'gys'
        how = side.choice(('free', 'set_unchecked') if route == 'lam' else ('free',))
        mut = f'{changed}.free()' if how == 'free' else f'{changed}.set_unchecked(0, 9)'
        g.tag(how)
    g.tag(route, 'near' if near else 'mut')
    early = near or g.chance(0.15)
    if early and not near:
        # read the view before the change, never after: fine
        b.line('println("{vw.len()}")')
    if route == 'lam':
        g.need('apply')
        b.line(f'apply(func() {{\n    {ind(mut)}\n}})')
    else:
        top(g, f'func mutate() {{\n    {ind(mut)}\n}}')
        if route == 'chain':
            top(g, 'func mutate_1() {\n    mutate()\n}')
            b.line('mutate_1()')
        else:
            b.line('mutate()')
    if not early or near:
        how = g.pick('len', 'index', 'defer', 'callee', 'loop')
        g.tag('read_' + how)
        if how == 'len':
            b.line('println("{vw.len()}")')
        elif how == 'index':
            b.open('if vw.len() > 0')
            b.line('println("{vw[0]}")')
            b.close()
        elif how == 'defer':
            b.line('defer println("{vw.len()}")')
        elif how == 'callee':
            top(g, 'func vsum(v: View[Int]) -> Int {\n    var n = 0\n    for x in v {\n'
                   '        n += x\n    }\n    return n\n}')
            b.line('println("{vsum(vw.as_view())}")' if vk == 'mut' else 'println("{vsum(vw)}")')
        else:
            b.open('for x in vw')
            b.line('println("{x}")')
            b.close()
    g.safe = near or early
    g.must = not g.safe
    return b


# ------------------------------------------------------------------ comptime

ABSORB = '''interface Absorb {
    func absorb(p: *Cell) {
        comptime for f in fields(Self) {
            comptime if f.is_nullable {
                self.(f) = p
            }
        }
    }
    readonly func total() -> Int {
        var n = 0
        comptime for f in fields(Self) {
            comptime if f.is_nullable {
                val q = self.(f)
                if q != null {
                    n += q.v
                }
            }
        }
        return n
    }
}'''

CLEAR_PTRS = '''func clear_ptrs[T](var x: T) {
    comptime for f in fields(T) {
        comptime if f.is_nullable {
            x.(f) = null
        }
    }
}'''


def area_comptime(g):
    """Code the compiler writes: an interface default that stores a pointer
    in every nullable field of the object (`comptime for f in fields(Self)`,
    `comptime if f.is_nullable`, `self.(f) = p`) and one that reads them
    back, a generic function that clears them (`fields(T)`), and loop
    bounds from `comptime` calls. The pointer is to a block local, heap or
    an arena value, read before or after it ended."""
    g.family = 'comptime'
    nf = g.rng.randint(1, 3)
    fields = []
    for i in range(nf + g.rng.randint(0, 2)):
        fields.append((f'f{i}', '?*Cell' if i < nf else 'Int'))
    g.rng.shuffle(fields)
    top(g, ABSORB)
    top(g, CLEAR_PTRS)
    params = ', '.join(f'{n}: {t}' for n, t in fields)
    assigns = '\n'.join(f'        self.{n} = {n}' for n, t in fields)
    flds = '\n'.join(f'    var {n}: {t}' for n, t in fields)
    top(g, f'object Rec impl Absorb {{\n{flds}\n    init({params}) {{\n{assigns}\n    }}\n}}')
    top(g, 'func steps(n: Int) -> Int {\n    var k = 0\n    for i in range(n) {\n        k += i\n'
           '    }\n    return k\n}')
    top(g, f'val NSTEP = comptime steps({g.pick(1, 2, 3)})')
    args = ', '.join('null' if t == '?*Cell' else str(g.rng.randrange(9)) for n, t in fields)
    b = Body()
    b.line(f'var r = Rec({args})')
    storage = g.pick('block', 'heap', 'arena')
    late = g.chance(0.6)
    repair = None
    g.tag(storage)
    if storage == 'block':
        turns = g.chance(0.4)
        b.open('for i in range(NSTEP + 1)' if turns else '')
        if turns:
            # each turn's absorb() puts a live pointer back: the store adds
            g.tag('turns')
        b.line(f'val c = Cell({g.rng.randrange(1, 99)})')
        b.line('r.absorb(c)')
        if not late:
            b.line('println("{r.total()}")')
        b.close()
    elif storage == 'heap':
        b.line(f'val c = heap Cell({g.rng.randrange(1, 99)})')
        b.line('r.absorb(c)')
        if not late:
            b.line('println("{r.total()}")')
        g.guarded(b, 'free c', closure=False)
    else:
        b.line('val a = Arena(4096)')
        b.line(f'val c = heap(in: a) Cell({g.rng.randrange(1, 99)})')
        b.line('r.absorb(c)')
        if not late:
            b.line('println("{r.total()}")')
        g.guarded(b, 'a.reset()')
    if late and g.chance(0.25):
        repair = g.pick('call', 'direct')
        if repair == 'call':
            b.line('clear_ptrs(r)')
        else:
            for n, t in fields:
                if t == '?*Cell':
                    b.line(f'r.{n} = null')
        g.tag('repair_' + repair)
    if late:
        use(g, b, 'r.total()', g.pick('here', 'here', 'defer', 'cond'))
    g.safe = not late or repair is not None
    return b


# ------------------------------------------------------------------ stdlib summaries

def area_stdlib(g):
    """Calls whose summaries the standard library declares: a raylib
    `Image` used after `unload()` (`consumes(self)`, B2), directly, under a
    condition, through a `var` parameter helper (`consumes(a)`) or by
    `defer`; a pointer kept in a `Mutex` or an `RWLock` through a guard (a
    `val` guard, the `lock()` call itself, a helper given the guard) and
    read through a later guard after its block ended; a
    `StringBuilder` view (`bytes()`) read after a closure grew the
    builder."""
    g.family = 'stdlib'
    kind = g.pick('image', 'image', 'lock', 'lock', 'lock', 'sb')
    g.tag(kind)
    b = Body()
    if kind == 'image':
        # raylib is linked by `ironc build`, not by the cached runtime
        g.own_build = True
        g.imports = ['raylib']
        b.line('var img = Image.color(Int32(2), Int32(3), WHITE)')
        how = g.pick('direct', 'direct', 'cond', 'helper', 'defer', 'replaced')
        g.tag('unload_' + how)
        late = g.chance(0.65)
        use_e = g.pick('img.width', 'img.get_color(Int32(0), Int32(0)).r', 'img.copy().height')
        if not late:
            b.line(f'println("{{{use_e}}}")')
        if how == 'direct':
            b.line('img.unload()')
        elif how == 'cond':
            b.open(f'if cond({g.k()})')
            b.line('img.unload()')
            b.close()
        elif how == 'helper':
            top(g, 'func finish(var i: Image) {\n    i.unload()\n}')
            b.line('finish(img)')
        elif how == 'defer':
            b.line('defer img.unload()')
        else:
            b.line('img.unload()')
            b.line('img = Image.color(Int32(1), Int32(1), WHITE)')
        if late:
            b.line(f'println("{{{use_e}}}")')
        if how == 'replaced':
            b.line('img.unload()')
        broken = late and how in ('direct', 'helper')
        g.safe = not late or how in ('defer', 'replaced')
        # `use_e` reads memory unload() freed: no run-time check sees it
        g.must = broken
        if how == 'cond' and late:
            g.safe = False
        # the image the program forgot to unload leaks: nothing checks that
        return b
    if kind == 'lock':
        lk = g.pick('mutex', 'rwlock')
        how = g.pick('val', 'call', 'helper', 'var_guard')
        g.tag(lk, 'guard_' + how)
        b.line('val m = Mutex[?*Cell](null)' if lk == 'mutex' else 'val m = RWLock[?*Cell](null)')
        lock = 'lock' if lk == 'mutex' else 'write'
        read = 'lock' if lk == 'mutex' else 'read'
        gt = 'MutexGuard[?*Cell]' if lk == 'mutex' else 'RWWriteGuard[?*Cell]'
        late = g.chance(0.6)
        b.open('')
        b.line(f'val c = Cell({g.rng.randrange(1, 99)})')
        if how == 'val':
            b.line(f'val gd = m.{lock}()')
            b.line('gd.set(c)')
        elif how == 'call':
            b.line(f'm.{lock}().set(c)')
        elif how == 'helper':
            top(g, f'func put(gd: {gt}, q: *Cell) {{\n    gd.set(q)\n}}')
            b.line(f'val gd = m.{lock}()')
            b.line('put(gd, c)')
        else:
            b.line(f'var gd = m.{lock}()')
            b.line('gd.set(c)')
        if not late:
            b.line(f'val q0 = m.{read}().get()' if how != 'val' and how != 'var_guard' and how != 'helper'
                   else 'val q0 = gd.get()')
            b.open('if q0 != null')
            b.line('println("{q0.v}")')
            b.close()
        b.close()
        if late:
            b.line(f'val r = m.{read}()')
            b.line('val q = r.get()')
            b.open('if q != null')
            b.line('println("{q.v}")')
            b.close()
        g.safe = not late
        return b
    # StringBuilder
    b.line('var sb = StringBuilder()')
    b.line('sb.push_str("abc")')
    b.line('val bs = sb.bytes()')
    near = g.chance(0.3)
    g.need('apply')
    if near:
        b.line('println("{bs.len()}")')
        b.line('apply(func() {\n    sb.push_str("defghijklmnopqrstuvwxyz0123456789")\n})')
        g.tag('near')
    else:
        b.line('apply(func() {\n    sb.push_str("defghijklmnopqrstuvwxyz0123456789")\n})')
        b.line('println("{bs.len()} {bs[0]}")')
    b.line('println("{sb.finish()}")')
    g.safe = near
    g.must = not near
    return b


# ------------------------------------------------------------------ operands
#
# An operand read in place and a later operand of the same operation that
# changes the place (#1522). The memory the earlier operand refers to is
# freed before the operation uses it: no run-time check looks, so the truth
# is the generator's own (a small model: what is read, how, what the later
# operand changes, and in which order the two are written).

OPERAND_DECLS = {
    'oname': 'func oname(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}',
    'owidth': 'func owidth(k: String, n: Int) -> Int {\n    return k.upper().len() + n\n}',
    'owidth2': 'func owidth2(n: Int, k: String) -> Int {\n    return k.upper().len() + n\n}',
    'owptr': 'func owptr(k: *String, n: Int) -> Int {\n    return k.upper().len() + n\n}',
    'owptr2': 'func owptr2(n: Int, k: *String) -> Int {\n    return k.upper().len() + n\n}',
    'ototal': 'func ototal(k: [String], n: Int) -> Int {\n    return k[0].upper().len() + n\n}',
    'ototal2': 'func ototal2(n: Int, k: [String]) -> Int {\n    return k[0].upper().len() + n\n}',
    'oid': 'func oid(n: Int) -> Int {\n    return n\n}',
    'OQ': 'object OQ {\n    var a: String\n    var n: Int\n    init(a: String, n: Int) {\n'
          '        self.a = a.upper()\n        self.n = n\n    }\n}',
    'OPair': 'object OPair {\n    val a: String\n    val n: Int\n}',
    'OP': 'object OP {\n    var nm: String\n    init(nm: String) {\n        self.nm = nm\n    }\n'
          '    readonly func w(n: Int) -> Int {\n        return self.nm.upper().len() + n\n    }\n'
          '    func reset() -> Int {\n        self.nm = oname(8)\n        return 2\n    }\n}',
    'opw': 'func opw(p: OP, n: Int) -> Int {\n    return p.nm.upper().len() + n\n}',
    # the changes: a list replaced, emptied, one element replaced where it is
    'o_assign': 'func o_assign(var xs: [String]) -> Int {\n    xs = [oname(7)]\n    return 5\n}',
    'o_clear': 'func o_clear(var xs: [String]) -> Int {\n    xs.clear()\n    return 5\n}',
    'o_chain': 'func o_chain(var xs: [String]) -> Int {\n    return o_assign(xs) + 1\n}',
    'o_under': 'func o_under(var xs: [String], k: Int) -> Int {\n    if cond(k) {\n        xs = [oname(7)]\n'
               '    }\n    return 5\n}',
    'o_elem': 'func o_elem(var xs: [String]) -> Int {\n    xs[0] = oname(5)\n    return 1\n}',
    'oxs': 'var oxs = [oname(1), oname(2)]',
    'oys': 'var oys = [oname(3), oname(4)]',
    'o_gassign': 'func o_gassign() -> Int {\n    oxs = [oname(7)]\n    return 5\n}',
    'o_gother': 'func o_gother() -> Int {\n    oys = [oname(7)]\n    return 5\n}',
    'o_renew': 'func o_renew(var p: OP) -> Int {\n    p = OP(oname(4))\n    return 1\n}',
    'o_rename': 'func o_rename(var p: OP) -> Int {\n    p.nm = oname(4)\n    return 1\n}',
}
OPERAND_DECLS.update({
    # a callee that runs a function and reads what it was lent after, or before
    'o_after': 'func o_after(k: [String], f: func() -> Void) -> Int {\n    f()\n'
               '    return k[0].upper().len() + k.len()\n}',
    'o_after_s': 'func o_after_s(k: String, f: func() -> Void) -> Int {\n    f()\n'
                 '    return k.upper().len()\n}',
    'o_before': 'func o_before(k: [String], f: func() -> Void) -> Int {\n'
                '    val n = k[0].upper().len() + k.len()\n    f()\n    return n\n}',
    'o_run': 'func o_run(f: func() -> Void) {\n    f()\n}',
    'o_after2': 'func o_after2(k: [String], f: func() -> Void) -> Int {\n    o_run(f)\n'
                '    return k[0].upper().len() + k.len()\n}',
    'o_gclob': 'func o_gclob() {\n    oxs = [oname(7)]\n}',
    'o_gclob_other': 'func o_gclob_other() {\n    oys = [oname(7)]\n}',
    'o_pick': 'func o_pick(n: Int) -> func() -> Void {\n    if cond(n) {\n        return o_gclob\n    }\n'
              '    return o_gclob\n}',
    'o_self': 'func o_self(k: [String]) -> Int {\n    oxs = [oname(7)]\n'
              '    return k[0].upper().len() + k.len()\n}',
})
OPERAND_DEPS = {'o_after2': ('o_run',), 'o_gclob': ('oxs',), 'o_gclob_other': ('oys',),
                'o_pick': ('o_gclob',), 'o_self': ('oxs',),'o_chain': ('o_assign',), 'o_gassign': ('oxs',), 'o_gother': ('oys',),
                'opw': ('OP',), 'o_renew': ('OP',), 'o_rename': ('OP',)}


def odecl(g, *names):
    for n in names:
        for d in OPERAND_DEPS.get(n, ()):
            odecl(g, d)
        top(g, OPERAND_DECLS[n])


def operand_callee(g, b):
    """The callee itself changes what it was lent by value: it assigns the
    global, or runs a function (a lambda, a named function, a function
    value) that does, and reads its parameter afterwards. Near misses: the
    function changes another list, the callee reads its parameter only
    before it runs the function, or the list lent is a local nothing else
    refers to. A callee that reads its parameter only before it runs the
    function is rejected too and counted apart (`lent_during`)."""
    odecl(g, 'oxs', 'oys')
    g.tag('callee')
    how = g.pick('self', 'lambda', 'named', 'value', 'chain')
    near = g.pick('other', 'before', 'local') if g.chance(0.4) else None
    if how == 'self':
        near = None
    if how == 'value' and near in ('other', 'before'):
        # a function value is not followed: rejected whatever it does
        near = 'local'
    g.tag('fn_' + how)
    if near:
        g.tag('near_' + near)
    lent = 'oxs'
    if near == 'local':
        b.line('val ls = [oname(1), oname(2)]')
        lent = 'ls'
    if how == 'self':
        odecl(g, 'o_self')
        b.line('println("{o_self(oxs)}")')
        g.safe, g.must = False, True
        return b
    clob = 'o_gclob_other' if near == 'other' else 'o_gclob'
    odecl(g, clob)
    target = 'oys' if near == 'other' else 'oxs'
    if how == 'lambda':
        fn = f'func() {{\n    {target} = [oname(9)]\n}}'
    elif how == 'value':
        odecl(g, 'o_pick')
        b.line(f'val fv = o_pick({g.k()})')
        fn = 'fv'
    else:
        fn = clob
    callee = 'o_before' if near == 'before' else 'o_after2' if how == 'chain' else 'o_after'
    if callee == 'o_after' and near is None and how != 'value' and g.chance(0.3):
        odecl(g, 'o_after_s')
        g.tag('string')
        b.line(f'val total = o_after_s(oxs[0], {fn})')
    else:
        odecl(g, callee)
        b.line(f'val total = {callee}({lent}, {fn})')
    b.line('println("{total}")')
    g.safe = near is not None
    g.must = near is None
    if near == 'before':
        # The callee is done with what it was lent before it runs the
        # function: no memory is read after it is freed. Rejected all the
        # same, since whether a callee uses a parameter after a function
        # returned does not tell whether it read it before (`width(k, f())`).
        g.safe = False
        g.tag('lent_during')
    return b


def operand_parts(g, b):
    """The shapes found by probing the rule (#1522): a reference to a part
    against a change of what holds it (`var` parameters, `self` inside a
    global), a `drop` block run by a later operand, the runtime's `forEach`
    given a function that replaces the list or the element, a callee that
    runs its function parameter as a later operand of its own call. Near
    misses: the change is of a value that cannot hold the part (an object
    of numbers), of another list, of another string. A string that may be a part
    of what is replaced is kept by a retain for the operation, so those two
    are correct programs as well (#1540)."""
    g.tag('parts')
    kind = g.pick('var_part', 'self_global', 'drop', 'foreach', 'foreach_elem', 'callee_operand')
    near = g.chance(0.4)
    g.tag(kind)
    if near:
        g.tag('near_other')
    odecl(g, 'owidth', 'OP')
    top(g, 'object ONum {\n    var n: Int\n    init(n: Int) {\n        self.n = n\n    }\n}')
    if kind == 'var_part':
        odecl(g, 'o_renew')
        top(g, 'func o_renum(var c: ONum) -> Int {\n    c = ONum(4)\n    return 1\n}')
        if near:
            top(g, 'func o_part(var c: ONum, var s: String) -> Int {\n    val n = owidth(s, o_renum(c))\n'
                   '    s = s + "x"\n    return n\n}')
            b.line('var p = OP(oname(1))')
            b.line('var c = ONum(1)')
            b.line('println("{o_part(c, p.nm)}")')
        else:
            top(g, 'func o_part(var p: OP, var s: String) -> Int {\n    val n = owidth(s, o_renew(p))\n'
                   '    s = s + "x"\n    return n\n}')
            b.line('var p = OP(oname(1))')
            b.line('println("{o_part(p, p.nm)}")')
    elif kind == 'self_global':
        top(g, 'object OHold {\n    var p: OInner\n    init(p: OInner) {\n        self.p = p\n    }\n}')
        top(g, 'var ohold = OHold(OInner(oname(1)))')
        top(g, 'var onum = ONum(1)')
        fn = 'o_renum_g' if near else 'o_rehold'
        top(g, 'func o_rehold() -> Int {\n    ohold = OHold(OInner(oname(2)))\n    return 1\n}')
        top(g, 'func o_renum_g() -> Int {\n    onum = ONum(2)\n    return 1\n}')
        top(g, 'object OInner {\n    var nm: String\n    init(nm: String) {\n        self.nm = nm\n    }\n'
               f'    func m() -> Int {{\n        val n = owidth(self.nm, {fn}())\n'
               '        self.nm = self.nm + "x"\n        return n\n    }\n}')
        b.line('println("{ohold.p.m()}")')
    elif kind == 'drop':
        odecl(g, 'oxs', 'oys')
        target = 'oys' if near else 'oxs'
        top(g, 'object ODrop {\n    var n: Int\n    init(n: Int) {\n        self.n = n\n    }\n'
               f'    drop {{\n        {target} = [oname(7)]\n    }}\n}}')
        b.line('println("{owidth(oxs[0], ODrop(1).n)}")')
    elif kind in ('foreach', 'foreach_elem'):
        b.line('var xs = [oname(1), oname(2)]')
        b.line('var ys = [oname(3), oname(4)]')
        target = 'ys' if near else 'xs'
        change = f'{target} = [oname(7)]' if kind == 'foreach' else \
            f'{target}[0] = oname(9)\n    {target}[1] = oname(8)'
        b.line(f'xs.forEach(func(s: String) {{\n    {change}\n    println(s.upper())\n}})')
    else:
        top(g, 'func o_use(s: String, f: func() -> Int) -> Int {\n    return owidth(s, f())\n}')
        b.line('var s = oname(1)')
        b.line('var t = oname(2)')
        target = 't' if near else 's'
        b.line(f'val total = o_use(s, func() -> Int {{\n    {target} = oname(7)\n    return 1\n}})')
        b.line('println("{total} {t.len()}")')
    g.safe = near or kind in ('var_part', 'self_global')
    g.must = not g.safe
    return b


def operand_values(g, b):
    """The shapes found by the second probe of the rule (#1522): the function
    called is a value (a named function held by a `val`, a closure lent the
    local it captures), a place given to a function value whose parameter is
    `var`, a fixed array read whole and one of its elements replaced, a
    `drop` block reached through an interface value, a lambda the callee
    runs from a list. Near misses: the function value, the later operand or
    the lambda changes another place."""
    g.tag('values')
    kind = g.pick('value_called', 'closure_called', 'var_given', 'fixed', 'drop_iface', 'lambda_list',
                  'call_result', 'list_free', 'clear_drop')
    near = g.chance(0.4)
    g.tag(kind)
    if near:
        g.tag('near_other')
    odecl(g, 'owidth')
    if kind == 'value_called':
        odecl(g, 'oxs', 'oys')
        top(g, 'func o_wipe_read(s: String) -> Int {\n    oxs = [oname(7)]\n    return owidth(s, 1)\n}')
        b.line('val u = o_wipe_read')
        if near:
            # a local that no closure shares: an unknown function cannot reach it
            b.line('var ls = [oname(1), oname(2)]')
            b.line('println("{u(ls[0])}")')
        else:
            b.line('println("{u(oxs[0])}")')
    elif kind == 'closure_called':
        b.line('var s = oname(1)')
        b.line('var t = oname(2)')
        target = 't' if near else 's'
        b.line(f'val u = func(k: String) -> Int {{\n    {target} = oname(7)\n    return owidth(k, 1)\n}}')
        b.line('println("{u(s)} {t.len()}")')
    elif kind == 'var_given':
        b.line('var xs = [oname(1), oname(2)]')
        b.line('var ys = [oname(3), oname(4)]')
        if near:
            # by value: a function value with a `var` parameter given `ys`
            # frees it under the caller, with or without an earlier operand
            top(g, 'func o_count(k: [String]) -> Int {\n    return k.len()\n}')
            b.line('val f = o_count')
            b.line('println("{owidth(xs[0], f(ys))}")')
        else:
            odecl(g, 'o_assign')
            b.line('val f = o_assign')
            b.line('println("{owidth(xs[0], f(xs))}")')
    elif kind == 'fixed':
        top(g, 'func o_first(a: [String; 2], n: Int) -> Int {\n    return owidth(a[0], n)\n}')
        top(g, 'func o_set0(var a: [String; 2]) -> Int {\n    a[0] = oname(9)\n    return 1\n}')
        b.line('var arr: [String; 2] = [oname(1), oname(2)]')
        b.line('var brr: [String; 2] = [oname(3), oname(4)]')
        b.line(f'println("{{o_first(arr, o_set0({"brr" if near else "arr"}))}}")')
    elif kind == 'drop_iface':
        odecl(g, 'oxs', 'oys')
        target = 'oys' if near else 'oxs'
        top(g, 'object ODropI {\n    var n: Int\n    init(n: Int) {\n        self.n = n\n    }\n'
               f'    drop {{\n        {target} = [oname(7)]\n    }}\n}}')
        top(g, 'interface OThing {\n    func id() -> Int\n}')
        top(g, 'patch object ODropI impl OThing {\n    func id() -> Int {\n        return self.n\n    }\n}')
        top(g, 'var othing: OThing? = ODropI(1)')
        top(g, 'func o_unthing() -> Int {\n    othing = null\n    return 1\n}')
        b.line('println("{owidth(oxs[0], o_unthing())}")')
    elif kind == 'call_result':
        # the later operand changes the object through a handle that is the
        # result of a call; the near miss only reads through it
        top(g, 'object OHold2 {\n    var items: [String]\n    init() {\n        self.items = [oname(1), oname(2)]\n    }\n'
               '    func reset() -> Int {\n        self.items = [oname(7)]\n        return 1\n    }\n'
               '    readonly func count() -> Int {\n        return self.items.len()\n    }\n}')
        top(g, 'func o_same(h: shared OHold2) -> shared OHold2 {\n    return h\n}')
        b.line('val h = shared OHold2()')
        b.line(f'println("{{owidth(h.items[0], o_same(h).{"count" if near else "reset"}())}}")')
    elif kind == 'list_free':
        odecl(g, 'oxs', 'oys')
        target = 'oys' if near else 'oxs'
        top(g, f'func o_free() -> Int {{\n    {target}.free()\n    return 1\n}}')
        b.line('println("{owidth(oxs[0], o_free())}")')
    elif kind == 'clear_drop':
        # `clear()` runs the drop block of each element while it works on
        # the list; the block replaces that list, or another one
        top(g, 'var o_armed = 1')
        target = 'o_others' if near else 'o_drops'
        top(g, 'object ODropE {\n    var n: Int\n    var nm: String\n    init(n: Int) {\n        self.n = n\n'
               '        self.nm = oname(n)\n    }\n'
               f'    drop {{\n        if self.n == 5 and o_armed == 1 {{\n            o_armed = 0\n'
               f'            {target} = [ODropE(1), ODropE(2), ODropE(3), ODropE(4)]\n        }}\n    }}\n}}')
        top(g, 'var o_drops = [ODropE(5), ODropE(6), ODropE(7)]')
        top(g, 'var o_others = [ODropE(8)]')
        b.line('o_drops.clear()')
        b.line('println("{o_drops.len()} {o_others.len()}")')
    else:
        odecl(g, 'OP')
        top(g, 'func o_via_list(s: String, f: func() -> Int) -> Int {\n    val fs = [f]\n'
               '    val n = fs[0]()\n    return owidth(s, n)\n}')
        b.line('val h = shared OP(oname(1))')
        b.line('var t = oname(2)')
        # another handle of the same type may name the same object: the near
        # miss changes a local string instead
        target = 't' if near else 'h.nm'
        b.line(f'val total = o_via_list(h.nm, func() -> Int {{\n    {target} = oname(7)\n    return 1\n}})')
        b.line('println("{total} {t.len()}")')
    g.safe = near
    g.must = not near
    return b


def area_operand(g):
    """An operand that names a place (a list element, a whole list, a field,
    an object) is read where it is, and a later operand of the same call,
    construction, operator or interpolation replaces or empties the place
    (`g.must`). Near misses (`g.safe`): the later operand changes something
    else, is written first, is evaluated into a binding before, the earlier
    operand is a copy, the operation keeps its own copy of what it reads,
    or one element is replaced under a list read whole."""
    g.family = 'operand'
    odecl(g, 'oname')
    b = Body()
    r = g.rng.random()
    if r < 0.2:
        return operand_callee(g, b)
    if r < 0.4:
        return operand_parts(g, b)
    if r < 0.55:
        return operand_values(g, b)
    what = g.pick('elem', 'elem', 'elem', 'list', 'field', 'object')
    g.tag(what)
    near = g.pick(None, None, None, 'other', 'first', 'bound', 'copy', 'stored', 'inplace') \
        if g.chance(0.45) else None
    # the place and the changes that free what a read of it refers to
    if what in ('elem', 'list'):
        glob = g.chance(0.3)
        if near == 'inplace':
            what = 'list'
            g.tags[-1] = 'list'
        if glob:
            odecl(g, 'oxs', 'oys')
            xs, other = 'oxs', 'oys'
        else:
            b.line('var xs = [oname(1), oname(2)]')
            b.line('var ys = [oname(3), oname(4)]')
            xs, other = 'xs', 'ys'
        g.tag('global' if glob else 'local')
        target = other if near == 'other' else xs
        kinds = ['assign', 'clear', 'chain', 'under', 'nested']
        if what == 'elem':
            kinds.append('elem')
        if glob:
            kinds.append('named')
        if what == 'list' and near in ('copy', 'stored'):
            near = 'first'
        if near in ('bound', 'first'):
            # the place is read after the change: an emptied list has no
            # first element to read
            kinds = [k for k in kinds if k != 'clear']
        ch = 'elem' if near == 'inplace' else g.pick(*kinds)
        g.tag('ch_' + ch)
        if ch == 'named':
            fn = 'o_gother' if near == 'other' else 'o_gassign'
            odecl(g, fn)
            later = f'{fn}()'
        elif ch == 'under':
            odecl(g, 'o_under')
            # cond() holds for these: the checker cannot see that it does
            later = f'o_under({target}, {g.pick(1, 4)})'
        elif ch == 'nested':
            odecl(g, 'o_assign', 'oid')
            later = f'oid(oid(o_assign({target})) + 1)'
        else:
            odecl(g, 'o_' + ch)
            later = f'o_{ch}({target})'
        place = f'{xs}[0]' if what == 'elem' else xs
    else:
        odecl(g, 'OP')
        b.line('var p = OP(oname(1))')
        b.line('var q = OP(oname(2))')
        target = 'q' if near == 'other' else 'p'
        if near == 'inplace':
            near = 'other'
            target = 'q'
        ch = g.pick('renew', 'rename', 'reset', 'lambda')
        g.tag('ch_' + ch)
        if ch == 'reset':
            later = f'{target}.reset()'
        elif ch == 'lambda':
            # a closure kept in a binding: its body is what the call does
            b.line(f'val of = func() -> Int {{\n    {target}.nm = oname(9)\n    return 1\n}}')
            later = 'of()'
        else:
            odecl(g, 'o_' + ch)
            later = f'o_{ch}({target})'
        place = 'p.nm' if what == 'field' else 'p'
    if near:
        g.tag('near_' + near)
    if near == 'bound':
        b.line(f'val on = {later}')
        later = 'on'
    # the operation
    if what in ('elem', 'field'):
        earlier = place + '.upper()' if near == 'copy' else place
        if near == 'stored':
            form = g.pick('positional', 'literal', 'push', 'put')
        elif near == 'first':
            form = 'call'
        else:
            form = g.pick('call', 'call', 'init', 'concat', 'compare', 'interp', 'method', 'get_or')
            if what == 'elem' and form == 'call' and near is None and g.chance(0.25):
                form = 'getter'
        # The element is given to a `*String` parameter (#2767): the pointer
        # is made where the argument is written, and the later argument
        # that frees the buffer runs before the call. Drawn from a copy of
        # the stream, so the programs of the seeds are the ones they were
        # before it was drawn.
        side = random.Random()
        side.setstate(g.rng.getstate())
        pointer = what == 'elem' and form == 'call' and near in (None, 'other', 'first', 'bound') \
            and side.choice((False, True))
        if pointer:
            form = 'pointer'
        g.tag(form)
        if pointer:
            fn = 'owptr2' if near == 'first' else 'owptr'
            odecl(g, fn)
            args = f'{later}, {earlier}' if near == 'first' else f'{earlier}, {later}'
            b.line(f'println("{{{fn}({args})}}")')
        elif near == 'first':
            odecl(g, 'owidth2')
            b.line(f'println("{{owidth2({later}, {earlier})}}")')
        elif form == 'call':
            odecl(g, 'owidth')
            b.line(f'println("{{owidth({earlier}, {later})}}")')
        elif form == 'getter':
            odecl(g, 'owidth')
            b.line(f'println("{{owidth({xs}.get(0), {later})}}")')
        elif form == 'init':
            odecl(g, 'OQ')
            b.line(f'val oq = OQ({earlier}, {later})')
            b.line('println("{oq.a} {oq.n}")')
        elif form == 'concat':
            b.line(f'println({earlier} + oname({later}))')
        elif form == 'compare':
            b.line(f'println("{{{earlier} == oname({later})}}")')
        elif form == 'interp':
            b.line(f'println("{{{earlier}}} {{{later}}}")')
        elif form == 'method':
            b.line(f'println("{{{earlier}.contains(oname({later}))}}")')
        elif form == 'get_or':
            b.line('var om: Map[String, Int] = Map()')
            b.line('om.put(oname(1), 3)')
            b.line(f'println("{{om.get_or({earlier}, {later})}}")')
        elif form == 'positional':
            odecl(g, 'OPair')
            b.line(f'val pr = OPair({earlier}, {later})')
            b.line('println("{pr.a.upper()} {pr.n}")')
        elif form == 'literal':
            b.line(f'val kept = [{earlier}, oname({later})]')
            b.line('println("{kept[0].upper()} {kept.len()}")')
        elif form == 'push':
            b.line('var zs: [String] = []')
            b.line(f'zs.push({earlier})')
            b.line(f'println("{{zs[0].upper()}} {{{later}}}")')
        else:
            b.line('var om: Map[String, Int] = Map()')
            b.line(f'om.put({earlier}, {later})')
            b.line('println("{om.len()}")')
    elif what == 'list':
        if near == 'first':
            odecl(g, 'ototal2')
            b.line(f'println("{{ototal2({later}, {place})}}")')
        else:
            odecl(g, 'ototal')
            b.line(f'println("{{ototal({place}, {later})}}")')
    else:
        if near in ('copy', 'stored'):
            near = 'bound'
            g.tags[-1] = 'near_bound'
            b.line(f'val on = {later}')
            later = 'on'
        form = 'call' if near == 'first' else g.pick('call', 'receiver')
        g.tag(form)
        if near == 'first':
            top(g, 'func opw2(n: Int, p: OP) -> Int {\n    return p.nm.upper().len() + n\n}')
            b.line(f'println("{{opw2({later}, p)}}")')
        elif form == 'call':
            odecl(g, 'opw')
            b.line(f'println("{{opw(p, {later})}}")')
        else:
            b.line(f'println("{{p.w({later})}}")')
    g.safe = near is not None
    g.must = near is None
    if what == 'elem' and form == 'pointer' and ch == 'elem' and near is None:
        # The element is replaced where it lies and the buffer stays: the
        # callee reads the new element through the pointer, which is what
        # a pointer to the place means. Accepted, and runs clean.
        g.must = False
        g.safe = True
        g.tag('in_place')
    if what == 'list' and ch == 'clear' and near is None:
        # clear() empties the slots and keeps the buffer: the list read
        # before it still has its old length and reads empty elements, not
        # freed memory. Rejected all the same (the list was restructured
        # under a read of it), and counted apart.
        g.must = False
        g.tag('stale_length')
    return b


# ------------------------------------------------------------------ the oracle's additions

# A known gap that rejects a correct program: a `false_reject` of a program
# with one of these tags is counted as `known_gap` under that name.
#   store_adds   a store by a call (a `var` parameter helper, `Map.put`, a
#                generic setter) is added to what the destination held, so a
#                live pointer stored after a stale one does not hide it
#                (BORROW-CHECK.md, "B1, the other way")
#   channel_drop a channel that outlives a local whose pointer was sent on it
#                and received again: the receive does not end the loan, and
#                the channel's `drop` counts as a use of what it held (#1647)
KNOWN_REJECTS = {'repair_call': 'store_adds', 'turns': 'store_adds',
                 'recv_in_block': 'channel_drop', 'chan_outlives': 'channel_drop'}


# A disagreement (or a `missed` rule) from a shape listed under "Not
# followed" in BORROW-CHECK.md: counted as `known_gap` under the name.
#   rc_aggregate  a pointer into a `shared` object kept in a row that stands
#                 for several pointers: a list, a map, an object whose field
#                 is a list, an interface value (B1, `forget_aggregate_rc`)
#   narrow_setter a call-scoped pointer into a narrowed variable stored by a
#                 call, read after the variable is given another value (B1)
#   rc_list_field a `shared` list in a field changed while it is iterated: the
#                 field may be given another list (B3, `start_for`)
#   iface_effects a list changed by the implementation of an interface method
#                 called while the list is held: B3 reads the effects of a
#                 body, and a call through an interface has none (B3)
#   method_writes a task that writes a `shared` object only inside a method
#                 it calls: what a method writes is a "may" fact, so B7
#                 counts the call as a read (B7, "a second holder")
#   ptr_field_set a list reached through a pointer field of a `var` holder,
#                 which a method may point elsewhere: which list the field
#                 names is not followed (B3, `field_pointee`)
#   payload_getter  a pointer into the value of an interface place that
#                 reaches the caller through a method of the object the
#                 place is a field of: the summary does not say that the
#                 result lies in that value (B1, #2124)
#   global_handle_copy  a local copy of a handle that B3 does not follow:
#                 the handle was read out of a field of a global (#1769,
#                 #1731)
def area_gap(tags):
    t = set(tags)
    if 'hcopy' in t and 'field_handle' in t:
        return 'global_handle_copy'
    if 'payload_getter' in t:
        return 'payload_getter'
    if {'ptrfield', 'retarget'} <= t:
        return 'ptr_field_set'
    if {'iter2', 'iface'} <= t:
        return 'iface_effects'
    if {'sharedw', 'method'} <= t and t & {'race_call', 'race_read'}:
        return 'method_writes'
    if t & {'shared'} and t & {'bag', 'map', 'ilist', 'iface'}:
        return 'rc_aggregate'
    if {'narrow', 'narrow_other'} <= t:
        return 'narrow_setter'
    if {'iter2', 'shared', 'field'} <= t:
        return 'rc_list_field'
    return None


def known_reject(tags):
    return next((KNOWN_REJECTS[t] for t in tags if t in KNOWN_REJECTS), None)


def area_chanreach(g):
    """A checked pointer sent on a channel, wider than `chanlocal` (#1639):
    where the channel reaches, what carries the pointer, and a handle are
    drawn too. The channel is declared
    in the function, in a task, in a closure, in the body of a parallel
    `for`, or in one of those inside another, as it is or behind a `shared`
    handle, and what is sent is the pointer or an object that holds it.
    Every program is one of three things, and the verdict is the one the
    same body gets when it is the body of the function:

      rejected (`g.must`)
        cross     the channel reaches another thread (a task or a closure
                  inside the body that declares it uses it, or it is given
                  to a function): the send is B7's, E0379
        dangling  the channel stays in its thread and is read after the
                  local whose address it holds ended (B1, E0376); the run
                  stops at the pointer check
        shared    the channel stays, behind a `shared` handle: a pointer
                  to a local is stored in a `shared` object (B4, E0378)
      accepted (`g.safe`)
        safe      the channel stays, is held by value, and the local is
                  declared before it: it outlives the channel
      a known gap, `channel_drop` (#1647; `g.safe`, counted when rejected)
        outlives  the channel stays and is never read after the local
                  ended, but is destroyed after it, still holding the
                  pointer: the local is declared after the channel, or in
                  a block inside its scope. The drop of a channel reads
                  nothing through what it holds; B1 counts it as a use.
    An accepted program of the first kind and a rejected one of the second
    both fail."""
    g.family = 'chanreach'
    home = g.pick('func', 'spawn', 'spawn', 'lambda', 'lambda', 'pfor', 'pfor',
                  'spawn_lambda', 'lambda_spawn', 'spawn_spawn')
    handle = g.chance(0.3)
    carrier = g.pick('ptr', 'ptr', 'box')
    reach = g.pick('local', 'local', 'local', 'local', 'task', 'closure', 'callee')
    store = g.pick('block', 'block', 'turn', 'maybe', 'frame', 'frame', 'frame_block',
                   'frame_block', 'late', 'early')
    g.tag(home, 'handle' if handle else 'plain', carrier, reach, store)
    elem = '*Cell' if carrier == 'ptr' else 'PtrBox'
    ctype = f'shared Channel[{elem}]' if handle else f'Channel[{elem}]'

    def sent(x):
        return x if carrier == 'ptr' else f'PtrBox({x})'

    def read(b, ch='ch', name='r'):
        if carrier == 'ptr':
            b.line(f'val p: *Cell = {ch}.recv()')
            b.line(f'val {name} = p.v')
        else:
            b.line(f'val bx = {ch}.recv()')
            b.line(f'val {name} = bx.p.v')

    c = Body(0)
    n = g.rng.randrange(1, 90)
    if store in ('frame', 'frame_block'):
        c.line(f'val x = Cell({n})')
    c.line(f'val ch = {"shared " if handle else ""}Channel[{elem}](4)')
    reader = None
    if reach == 'task':
        # a task of the declaring body takes what is sent
        rb = Body(1)
        read(rb)
        rb.line('return r')
        reader = 'await rd'
        c.line('val rd = spawn("rd") {\n' + '\n'.join(rb.lines) + '\n}')
    elif reach == 'closure':
        rb = Body(1)
        read(rb)
        rb.line('return r')
        reader = 'take()'
        c.line('val take = func() -> Int {\n' + '\n'.join(rb.lines) + '\n}')
    elif reach == 'callee':
        rb = Body(1)
        read(rb, 'q')
        rb.line('return r')
        top(g, f'func chan_take(q: {ctype}) -> Int {{\n' + '\n'.join(rb.lines) + '\n}')
        reader = 'chan_take(ch)'
    ended = store in ('block', 'turn', 'maybe')
    alive = store in ('frame', 'frame_block')
    if store == 'block':
        c.line(f'if true {{\n    val x = Cell({n})\n    ch.send({sent("x")})\n}}')
    elif store == 'turn':
        c.line(f'for j in range(2) {{\n    val x = Cell({n} + j)\n    ch.send({sent("x")})\n}}')
    elif store == 'maybe':
        c.line(f'val y = Cell({n + 1})')
        c.line(f'if cond({g.k()}) {{\n    val x = Cell({n})\n    ch.send({sent("x")})\n}} else {{\n'
               f'    ch.send({sent("y")})\n}}')
    elif store in ('frame', 'late'):
        if store == 'late':
            c.line(f'val x = Cell({n})')
        c.line(f'ch.send({sent("x")})')
    elif store == 'frame_block':
        c.line(f'if cond({g.k()}) {{\n    ch.send({sent("x")})\n}} else {{\n    ch.send({sent("x")})\n}}')
    else:
        # read in the block of the local, and the channel is not used again
        eb = Body(1)
        eb.line(f'val x = Cell({n})')
        eb.line(f'ch.send({sent("x")})')
        if reader:
            eb.line(f'r0 = {reader}')
        else:
            read(eb, name='r1')
            eb.line('r0 = r1')
        c.line('var r0 = 0')
        c.line('if true {\n' + '\n'.join(eb.lines) + '\n}')
        c.line('val r = r0')
    if store != 'early':
        if reader:
            c.line(f'val r = {reader}')
        else:
            read(c)
    if reach == 'local' and alive and not handle:
        g.safe = True
        g.tag('safe')
    elif reach == 'local' and not ended and not handle:
        g.safe = True
        g.tag('chan_outlives')
    else:
        g.must = True
        g.tag('cross' if reach != 'local' else 'dangling' if ended else 'shared')

    def wrap(kind, inner):
        """The lines of `inner`, which leave an Int in `r`, in a body of
        `kind` that leaves it in `r` again."""
        o = Body(0)
        text = '\n'.join('    ' + l for l in inner)
        if kind == 'spawn':
            o.line('val t = spawn("w") {\n' + text + '\n    return r\n}')
            o.line('val r = await t')
        elif kind == 'lambda':
            o.line('val f = func() -> Int {\n' + text + '\n    return r\n}')
            o.line('val r = f()')
        else:
            o.line('val total = Mutex(0)')
            o.line('for i in range(2) parallel {\n' + text + '\n    val tg = total.lock()\n'
                   '    tg.set(tg.get() + r)\n}')
            o.line('val r = total.lock().get()')
        return o.lines

    lines = c.lines
    if home != 'func':
        for kind in reversed(home.split('_')):
            lines = wrap(kind, lines)
    b = Body()
    for l in lines:
        b.line(l)
    b.line('println("{r}")')
    return b


def area_chanlocal(g):
    """A channel declared in a thread scope (a `spawn` body, a closure, a
    `parallel` loop body) never leaves it, so the loan rule follows it as a
    holder of the pointer sent on it (#1639). The pointer's target is a
    local of a block that always runs and ends before the receive: the read
    of what is received aborts at run time. Near misses (`g.safe`): the
    target is declared before the block, the receive and the read are in
    the block, or the channel carries the value and not a pointer. With the
    receive in the block the channel still outlives the local and its
    `drop` counts as a use of it: that near miss is the known gap
    `channel_drop` (#1647)."""
    g.family = 'chanlocal'
    scope = g.pick('spawn', 'lambda', 'parallel')
    near = g.pick(None, None, None, 'outer', 'inside', 'value')
    block = g.pick('if', 'loop')
    g.tag(scope, block, near or 'dies')
    if near == 'inside':
        g.tag('recv_in_block')
    v = g.rng.randrange(1, 99)
    elem = 'Int' if near == 'value' else '*Cell'
    sent = 'x.v' if near == 'value' else 'x'
    recv = f'val p: {elem} = inbox.recv()'
    read = 'p' if near == 'value' else 'p.v'
    head = 'if true' if block == 'if' else 'for j in range(1)'
    inner = []
    if near == 'outer':
        inner.append(f'val x = Cell({v})')
    inner.append(f'val inbox = Channel[{elem}](2)')
    inner.append(head + ' {')
    if near != 'outer':
        inner.append(f'    val x = Cell({v})')
    inner.append(f'    inbox.send({sent})')
    if near == 'inside':
        inner.append('    ' + recv)
        inner.append(f'    r = {read}')
        inner.append('}')
    else:
        inner.append('}')
        inner.append(recv)
        inner.append(f'r = {read}')
    b = Body()
    if scope == 'spawn':
        body = ['var r = 0'] + inner + ['return r']
        b.line('val t = spawn("w") {\n    ' + '\n    '.join(body) + '\n}')
        b.line('println("{await t}")')
    elif scope == 'lambda':
        body = ['var r = 0'] + inner + ['return r']
        b.line('val f = func() -> Int {\n    ' + '\n    '.join(body) + '\n}')
        b.line('println("{f()}")')
    else:
        body = ['var r = i'] + inner + ['println("{r}")']
        b.line('for i in range(2) parallel {\n    ' + '\n    '.join(body) + '\n}')
    g.safe = near is not None
    g.must = False
    return b


def area_wide(g):
    """A function with many effects (#1724). What a function changes is a
    set with no limit: its callers see the last list it changes as they see
    the first. `n` lists, each changed once by `pop`, `clear`, `push` or an
    assignment, spread over the function itself (`direct`), helpers it
    calls one after another (`parts`), a chain of helpers (`chain`) or two
    functions that call each other (`cycle`). The lists are globals, fields
    of the receiver, of a `var` parameter, or of an object in a field of
    one (`nested`).

    `for`: a loop over list `k` calls the function, and the change of that
    list removes elements or replaces it: the run aborts. `release`: the
    function's last statement assigns a field that holds the only `shared`
    handle to an object a pointer of the caller points into, and the caller
    reads through the pointer afterwards. Near misses (`g.safe`), which are
    exact: the loop is over a list of the same object the function leaves
    alone (`other`), the call comes after the loop (`after`), the pointer
    is last read before the call (`before`). The handle is made in the
    scenario and given to the object: one made in an `init` is not followed
    (manual 6.9.12)."""
    g.family = 'wide'
    rng = g.rng
    n = g.pick(40, 48, 49, 50, rng.randrange(51, 120))
    root = g.pick('global', 'self', 'var', 'nested')
    split = g.pick('direct', 'parts', 'chain', 'cycle')
    hold = 'release' if root in ('self', 'var') and g.chance(0.25) else 'for'
    near = g.pick(None, None, None, 'other', 'after') if hold == 'for' else g.pick(None, None, 'before')
    k = min(n - 1, g.pick(0, 47, 48, n - 1, n - 1, rng.randrange(n)))
    g.tag(root, split, hold, near or 'breaks', 'over48' if k >= 48 else 'within48')
    name = lambda i: f'w{i:03d}'
    # the object the function is given, as the function names it and as
    # the scenario does
    inner = {'global': '', 'self': 'self.', 'var': 'w.', 'nested': 'o.inner.'}[root]
    outer = {'global': '', 'self': 'w.', 'var': 'w.', 'nested': 'o.inner.'}[root]
    param = {'global': '', 'self': '', 'var': 'var w: Wide', 'nested': 'var o: WideOuter'}[root]
    arg = {'global': '', 'self': '', 'var': 'w', 'nested': 'o'}[root]

    def change(i):
        op = g.pick('pop', 'clear', 'replace') if i == k else g.pick('pop', 'clear', 'push', 'replace')
        if op == 'replace':
            return f'{inner}{name(i)} = [{rng.randrange(9)}]'
        return f'{inner}{name(i)}.{op}({rng.randrange(9) if op == "push" else ""})'

    stmts = [change(i) for i in range(n)]
    if hold == 'release':
        stmts.append(f'{inner}r = shared WideP({rng.randrange(1, 99)})')
    parts = 1 if split == 'direct' else 2 if split == 'cycle' else rng.randrange(2, 5)
    cuts = sorted(rng.sample(range(1, len(stmts)), parts - 1)) if parts > 1 else []
    slices = [stmts[a:b] for a, b in zip([0] + cuts, cuts + [len(stmts)])]

    def call(fn, extra=''):
        args = ', '.join(x for x in (arg if root != 'self' else '', extra) if x)
        return f'self.{fn}({args})' if root == 'self' else f'{fn}({args})'

    def func(fn, body, extra=''):
        ps = ', '.join(x for x in (param, extra) if x)
        text = f'func {fn}({ps}) {{\n' + '\n'.join('    ' + x for x in body) + '\n}'
        return text

    funcs = []
    if split == 'direct':
        funcs.append(func('wide_change', slices[0]))
    elif split == 'parts':
        for i, sl in enumerate(slices):
            funcs.append(func(f'wide_part{i}', sl))
        funcs.append(func('wide_change', [call(f'wide_part{i}') for i in range(parts)]))
    elif split == 'chain':
        for i in reversed(range(parts)):
            body = list(slices[i])
            if i + 1 < parts:
                body.insert(rng.randrange(len(body) + 1), call(f'wide_part{i + 1}'))
            funcs.append(func('wide_change' if i == 0 else f'wide_part{i}', body))
    else:
        funcs.append(func('wide_ping', slices[0] + ['if n > 0 {', '    ' + call('wide_pong', 'n - 1'), '}'],
                          'n: Int'))
        funcs.append(func('wide_pong', slices[1] + ['if n > 0 {', '    ' + call('wide_ping', 'n - 1'), '}'],
                          'n: Int'))
        funcs.append(func('wide_change', [call('wide_ping', '1')]))

    fields = [name(i) for i in range(n)] + ['quiet']
    if root == 'global':
        g.tops.append('\n'.join(f'var {f}: [Int] = [1, 2, 3]' for f in fields))
        g.tops.extend(funcs)
    else:
        methods = ''
        if root == 'self':
            methods = '\n' + '\n'.join('    ' + ind(f) for f in funcs)
        g.tops.append('object WideP {\n    var hp: Int\n    init(hp: Int) {\n        self.hp = hp\n    }\n}')
        g.tops.append('object WideV {\n    val p: *Int\n}')
        g.tops.append('object Wide {\n    var r: shared WideP\n' +
                      '\n'.join(f'    var {f}: [Int]' for f in fields) +
                      '\n    init(r: shared WideP) {\n        self.r = r\n' +
                      '\n'.join(f'        self.{f} = [1, 2, 3]' for f in fields) + '\n    }' + methods + '\n}')
        if root == 'nested':
            g.tops.append('object WideOuter {\n    var inner: Wide\n    init() {\n'
                          '        self.inner = Wide(shared WideP(3))\n    }\n}')
        if root != 'self':
            g.tops.extend(funcs)

    b = Body()
    if root == 'nested':
        b.line('var o = WideOuter()')
    elif root != 'global':
        b.line('var w = Wide(shared WideP(3))')
    run = f'w.wide_change()' if root == 'self' else f'wide_change({arg})'
    if hold == 'release':
        b.line(f'val v = WideV({outer}r.hp)')
        b.line('println("{v.p}")')
        b.line(run)
        if near != 'before':
            b.line('println("{v.p}")')
    else:
        b.open(f'for x in {outer}{"quiet" if near == "other" else name(k)}')
        if near != 'after':
            b.line(run)
        b.line('println("{x}")')
        b.close()
        if near == 'after':
            b.line(run)
    b.line(f'println("{{{outer}{name(k)}.len()}}")')
    g.safe = near is not None
    g.must = False
    return b


def area_blocks(g):
    """A list changed under a loop by code the loop does not name (#1725).

    The list is a global or a field of a global object, and `change`
    empties, shortens or replaces it. `how` says what runs the change:

      drop    the `drop` block of `BRes`, where a value of it ends: a local
              of the loop body, a temporary, the old value of an
              assignment, the elements of a list that is cleared, the last
              `shared` handle; in the body, in a function it calls (one or
              two deep) or in a closure it gives to a function that runs it
      copy    the `copy` block of `BCop`, where a value is copied: bound to
              a second name, appended to a list, captured by a closure
      init    the `init` of `BMake`, in the body, a callee or a closure
      lambda  a function the body calls gives a lambda that does it to a
              function that runs it
      iter    no loop in the scenario: `beach(f)` runs a `for` loop over
              the global and calls `f` in it, itself, through a second
              function, in a method, or from a closure it runs there; the
              function given, a lambda or a named function, does the change

    Every break aborts at the list's run-time check. Near misses
    (`g.safe`), which are exact: the change is of the other list
    (`other`); the statement comes after the loop (`after`); the value was
    made before the loop and is only looked into under it, by a field, a
    method and a function it is lent to (`reads`); the callee never calls
    what it is given (`unrun`) or calls it after its loop (`outside`)."""
    g.family = 'blocks'
    rng = g.rng
    how = g.pick('drop', 'drop', 'copy', 'init', 'lambda', 'iter', 'iter')
    place = g.pick('global', 'field')
    op = g.pick('clear', 'pop', 'replace')
    if how == 'init' and op == 'replace':
        # an assignment to another object's field inside `init` is compiled
        # as a first store and carries no run-time check (#1758)
        op = 'clear'
    items, quiet = ('bitems', 'bquiet') if place == 'global' else ('bbag.xs', 'bbag.quiet')
    if place == 'global':
        g.tops.append('var bitems: [Int] = [1, 2, 3]\nvar bquiet: [Int] = [4, 5, 6]')
    else:
        g.tops.append('object BBag {\n    var xs: [Int]\n    var quiet: [Int]\n    init() {\n'
                      '        self.xs = [1, 2, 3]\n        self.quiet = [4, 5, 6]\n    }\n}\n'
                      'var bbag = BBag()')
    g.tops.append('func beat(n: Int) {\n}')
    g.tops.append('func brun(f: func() -> Void) {\n    f()\n}')
    if how == 'iter':
        near = g.pick(None, None, None, 'other', 'unrun', 'outside')
    elif how in ('drop', 'copy'):
        near = g.pick(None, None, None, 'other', 'after', 'reads')
    else:
        near = g.pick(None, None, None, 'other', 'after')
    target = quiet if near == 'other' else items
    change = f'{target} = []' if op == 'replace' else f'{target}.{op}()'
    if op == 'pop' and near == 'other':
        # a near miss runs to its end: the quiet list may be popped more
        # often than it has elements
        change = f'{target}.clear()'
    b = Body()

    if how == 'iter':
        relay = g.pick('direct', 'relay', 'method', 'closure')
        given = g.pick('lambda', 'lambda_call', 'named')
        g.tag(how, place, op, relay, given, near or 'breaks')
        call = 'f(x)' if relay != 'closure' else 'brun(func() {\n            f(x)\n        })'
        if near == 'unrun':
            loop = f'    for x in {items} {{\n        beat(x)\n    }}'
        elif near == 'outside':
            loop = f'    for x in {items} {{\n        beat(x)\n    }}\n    f(0)'
        else:
            loop = f'    for x in {items} {{\n        {call}\n    }}'
        if relay == 'method':
            g.tops.append('object BWalk {\n    val k: Int\n    readonly func each(f: func(Int) -> Void) {\n' +
                          '\n'.join('    ' + x for x in loop.split('\n')) + '\n    }\n}')
            b.line('val bw = BWalk(1)')
            run = 'bw.each'
        else:
            g.tops.append('func beach(f: func(Int) -> Void) {\n' + loop + '\n}')
            run = 'beach'
            if relay == 'relay':
                g.tops.append('func beach2(f: func(Int) -> Void) {\n    beach(f)\n}')
                run = 'beach2'
        if given == 'named':
            g.tops.append(f'func bchange_it(x: Int) {{\n    {change}\n}}')
            b.line(f'{run}(bchange_it)')
        elif given == 'lambda_call':
            g.tops.append(f'func bchange() {{\n    {change}\n}}')
            b.line(f'{run}(func(x: Int) {{\n    bchange()\n}})')
        else:
            b.line(f'{run}(func(x: Int) {{\n    {change}\n}})')
        b.line(f'println("{{{items}.len()}}")')
        g.safe = near is not None
        g.must = False
        return b

    # the statements that run the change, and what must be declared before
    # the loop for them
    before, stmts = [], []
    if how == 'drop':
        g.tops.append(f'object BRes {{\n    var k: Int\n    init(k: Int) {{\n        self.k = k\n    }}\n'
                      f'    drop {{\n        {change}\n    }}\n'
                      '    readonly func get() -> Int {\n        return self.k\n    }\n}')
        g.tops.append('func buse(r: BRes) -> Int {\n    return r.k\n}')
        site = g.pick('local', 'temp', 'assign', 'clear', 'shared')
        if site == 'local':
            stmts = ['val r = BRes(1)', 'beat(r.k)']
        elif site == 'temp':
            stmts = ['beat(BRes(1).k)']
        elif site == 'assign':
            before = ['var r = BRes(1)']
            stmts = ['r = BRes(2)', 'beat(r.k)']
        elif site == 'clear':
            before = ['var rs: [BRes] = [BRes(1)]']
            stmts = ['rs.clear()']
        else:
            stmts = ['val r = shared BRes(1)', 'beat(r.k)']
    elif how == 'copy':
        g.tops.append(f'object BCop {{\n    val k: Int\n    copy {{\n        {change}\n    }}\n'
                      '    readonly func get() -> Int {\n        return self.k\n    }\n}')
        g.tops.append('func buse(r: BCop) -> Int {\n    return r.k\n}')
        site = g.pick('local', 'push', 'capture')
        before = ['val r = BCop(1)']
        if site == 'local':
            stmts = ['val d = r', 'beat(d.k)']
        elif site == 'push':
            before.append('var cs: [BCop] = []')
            stmts = ['cs.push(r)']
        else:
            stmts = ['brun(func() {\n    beat(r.k)\n})']
    elif how == 'init':
        g.tops.append(f'object BMake {{\n    var k: Int\n    init() {{\n        self.k = 1\n        {change}\n    }}\n}}')
        site = 'direct'
        stmts = ['val m = BMake()', 'beat(m.k)']
    else:
        site = g.pick('direct', 'relay')
        if site == 'relay':
            g.tops.append('func brun2(f: func() -> Void) {\n    brun(f)\n}')
        runner = 'brun2' if site == 'relay' else 'brun'
        g.tops.append(f'func bchange_in_lambda() {{\n    {runner}(func() {{\n        {change}\n    }})\n}}')
        stmts = ['bchange_in_lambda()']

    # where the statements are: in the body, in a function it calls, or in
    # a closure it gives to a function that runs it. A function has no
    # access to the locals declared before the loop.
    depth = 'body'
    if near != 'reads' and not before and how != 'lambda':
        depth = g.pick('body', 'body', 'callee', 'callee2', 'closure')
    if depth in ('callee', 'callee2'):
        g.tops.append('func bwork() {\n' + '\n'.join('    ' + x for x in stmts) + '\n}')
        if depth == 'callee2':
            g.tops.append('func bwork2() {\n    bwork()\n}')
        stmts = ['bwork2()' if depth == 'callee2' else 'bwork()']
    elif depth == 'closure':
        stmts = ['brun(func() {\n' + '\n'.join('    ' + x for x in stmts) + '\n})']
    g.tag(how, place, op, site, depth, near or 'breaks')

    if near == 'reads':
        # made before the loop, ended after it; only looked into under it
        made = 'var r = BRes(1)' if how == 'drop' else 'val r = BCop(1)'
        b.line(made)
        b.open(f'for x in {items}')
        b.line('beat(r.k + r.get() + buse(r) + x)')
        if how == 'drop':
            b.line('r.k = x')
        b.close()
    else:
        for x in before:
            b.line(x)
        b.open(f'for x in {items}')
        if near != 'after':
            for x in stmts:
                b.line(x)
        b.line('beat(x)')
        b.close()
        if near == 'after':
            for x in stmts:
                b.line(x)
    b.line(f'println("{{{items}.len()}}")')
    g.safe = near is not None
    g.must = False
    return b


def area_clash(g):
    """Two names of one list across a call (#1765).

    `cwalk` holds the list `xs` of the place named by `hold` in a `for`
    loop and changes `xs` of the place named by `via`:

      self_global    its receiver, and the global `cg`
      var_global     its `var` parameter, and the global `cg`
      handle_global  the object behind its handle parameter, and the one
                     behind the global handle `ch`
      global_self    the global `cg`, and its receiver
      self_var       its receiver, and its `var` parameter
      two_handles    the objects behind its two handle parameters

    The change is written in the loop (`direct`), in a function or method
    the loop calls (`call`), or in a lambda given to a function that runs
    it (`lambda`), and the scenario reaches `cwalk` itself or through one
    or two functions that hand their place on. A break gives `cwalk` one
    place under both names and aborts at the list's run-time check. Near
    misses (`g.safe`), which are exact: the call gives two places
    (`distinct`), the list changed is the other one of the object
    (`other`), the change comes after the loop (`after`)."""
    g.family = 'clash'
    shape = g.pick('self_global', 'self_global', 'var_global', 'handle_global', 'global_self',
                   'self_var', 'two_handles')
    op = g.pick('clear', 'pop', 'replace')
    near = g.pick(None, None, None, 'distinct', 'other', 'after')
    relay = g.pick(0, 0, 1, 2)
    # the name the change goes through, in `cwalk`
    target = {'self_global': 'cg', 'var_global': 'cg', 'handle_global': 'ch', 'global_self': 'self',
              'self_var': 'o', 'two_handles': 'b'}[shape]
    held = {'self_global': 'self', 'var_global': 'o', 'handle_global': 'a', 'global_self': 'cg',
            'self_var': 'self', 'two_handles': 'a'}[shape]
    far = target in ('cg', 'ch')
    via = g.pick('direct', 'call', 'lambda') if far else g.pick('direct', 'call')
    whole = shape in ('self_global', 'var_global') and via != 'lambda' and near != 'other' and \
        g.chance(0.2)
    g.tag(shape, op, via, f'relay{relay}', 'whole' if whole else 'list', near or 'breaks')
    field = 'quiet' if near == 'other' else 'xs'

    def change_of(t):
        if whole:
            return f'{t} = CG()'
        if op == 'replace':
            return f'{t}.{field} = []'
        # a near miss runs to its end: a list may be popped more often than
        # it has elements
        return f'{t}.{field}.{"clear" if op == "pop" and near else op}()'

    methods, funcs = [], []
    if via == 'direct':
        change = change_of(target)
    elif via == 'lambda':
        change = 'crun(func() {\n    ' + change_of(target) + '\n})'
        funcs.append('func crun(f: func() -> Void) {\n    f()\n}')
    elif far:
        change = 'cchange()'
        funcs.append('func cchange() {\n    ' + change_of(target) + '\n}')
    else:
        change = f'{target}.cchange()'
        methods.append('func cchange() {\n    ' + change_of('self') + '\n}')
    loop = [f'for x in {held}.xs {{']
    if near != 'after':
        loop += ['    ' + x for x in change.split('\n')]
    loop += [f'    {"self" if shape in ("self_global", "global_self", "self_var") else held}.n += x', '}']
    if near == 'after':
        loop += change.split('\n')

    def decl(name, params, body, method):
        text = f'func {name}({params}) {{\n' + '\n'.join('    ' + x for x in body) + '\n}'
        (methods if method else funcs).append(text)

    # (parameters, the arguments a relay hands on, is a method, bump a `var` parameter)
    params, hand, method = {
        'self_global': ('', '', True), 'global_self': ('', '', True),
        'var_global': ('var o: CG', 'o', False), 'handle_global': ('a: shared CG', 'a', False),
        'self_var': ('var o: CG', 'o', True),
        'two_handles': ('a: shared CG, b: shared CG', 'a, b', False)}[shape]
    bump = ['o.n += 1'] if 'var o' in params else []
    decl('cwalk', params, bump + loop, method)
    run = 'cwalk'
    for i in range(relay):
        name = f'crelay{i + 1}'
        decl(name, params, bump + [f'{"self." if method else ""}{run}({hand})'], method)
        run = name

    g.tops.append('object CG {\n    var xs: [Int]\n    var quiet: [Int]\n    var n: Int\n'
                  '    init() {\n        self.xs = [1, 2, 3]\n        self.quiet = [4, 5, 6]\n'
                  '        self.n = 0\n    }' +
                  ''.join('\n' + '\n'.join('    ' + x for x in m.split('\n')) for m in methods) +
                  '\n}')
    if 'cg' in (target, held):
        g.tops.append('var cg: CG = CG()')
    if target == 'ch':
        g.tops.append('var ch: shared CG = shared CG()')
    g.tops.extend(funcs)

    b = Body()
    distinct = near == 'distinct'
    if shape in ('self_global', 'global_self'):
        if distinct:
            b.line('var l = CG()')
        b.line(f'{"l" if distinct else "cg"}.{run}()')
        b.line('println("{cg.xs.len()} {cg.n}")')
    elif shape == 'var_global':
        if distinct:
            b.line('var l = CG()')
        b.line(f'{run}({"l" if distinct else "cg"})')
        b.line('println("{cg.xs.len()} {cg.n}")')
    elif shape == 'handle_global':
        if distinct:
            b.line('val k = shared CG()')
        b.line(f'{run}({"k" if distinct else "ch"})')
        b.line('println("{ch.xs.len()} {ch.n}")')
    elif shape == 'self_var':
        b.line('var l = CG()')
        if distinct:
            b.line('var m = CG()')
        b.line(f'l.{run}({"m" if distinct else "l"})')
        b.line('println("{l.xs.len()} {l.n}")')
    else:
        b.line('val k = shared CG()')
        if distinct:
            b.line('val j = shared CG()')
        b.line(f'{run}(k, {"j" if distinct else "k"})')
        b.line('println("{k.xs.len()} {k.n}")')
    g.safe = near is not None
    g.must = False
    return b


def area_values(g):
    """A list changed under a loop through a function value (#1763).

    The list is a global or a field of a global object; `vchange` empties,
    shortens or replaces it. `where` says whose loop it is:

      loop   the scenario loops over the list and its body runs `vchange`
             through a value: a `val` bound to it (`val`), to that `val`
             (`alias`) or to a lambda that calls it (`lam`), called by its
             name; one of these given to `vrun`, which calls what it is
             given (`valarg`, `lamarg`); `vrun` itself bound to a `val`
             and given the function or a lambda (`runner`, `runner_lam`);
             a lambda bound to a `val` that calls another one (`nested`);
             or a function the body calls that does one of these
             (`callee`, `callee_named`, `callee_lam`)
      iter   `veach(f)` loops over the global and runs `f` in the loop
             through a `val` bound to it (`bound`), through a lambda bound
             to a `val` that calls it (`wrapped`), by its name (`direct`),
             or `veach2(f)` hands it on through a `val` bound to `veach`
             (`relay`); the function given is named, a `val` bound to a
             named function, a `val` bound to a lambda, or a lambda.
             Who loops and who calls is the `route` (#2372): the function
             itself (no tag); the loop hands the value to a method that
             calls it (`handed`) or to an `init` that does (`inithanded`);
             the loop is in an `init` (`init`); a static method hands the
             value on to `veach` (`staticrelay`); a function gives `veach`
             a lambda that calls the value (`lamrelay`); and, for a list
             in a field, a method hands it on to the method of its
             receiver that loops (`selfrelay`), or to the method of a
             field of its receiver that does (`fieldrelay`), or the loop
             is over the list of a `var` parameter (`varparam`)

    Every break aborts at the list's run-time check. Near misses
    (`g.safe`), which are exact: the change is of the other list
    (`other`); the value runs after the loop (`after`, `outside`); the
    value is only bound again, or given to a function that never calls it
    (`unrun`)."""
    g.family = 'values'
    where = g.pick('loop', 'loop', 'iter')
    place = g.pick('global', 'field')
    op = g.pick('clear', 'pop', 'replace')
    items, quiet = ('vitems', 'vquiet') if place == 'global' else ('vbag.xs', 'vbag.quiet')
    if place == 'global':
        g.tops.append('var vitems: [Int] = [1, 2, 3]\nvar vquiet: [Int] = [4, 5, 6]')
    else:
        g.tops.append('object VBag {\n    var xs: [Int]\n    var quiet: [Int]\n    init() {\n'
                      '        self.xs = [1, 2, 3]\n        self.quiet = [4, 5, 6]\n    }\n}\n'
                      'var vbag = VBag()')
    bag_at = len(g.tops) - 1
    g.tops.append('func veat(n: Int) {\n}')
    g.tops.append('func vrun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('func vkeep(f: func() -> Void) {\n}')
    b = Body()

    def change_of(near):
        target = quiet if near == 'other' else items
        if op == 'replace':
            return f'{target} = []'
        # a near miss runs to its end: the quiet list may be popped more
        # often than it has elements
        return f'{target}.clear()' if op == 'pop' and near == 'other' else f'{target}.{op}()'

    if where == 'iter':
        relay = g.pick('bound', 'bound', 'wrapped', 'direct', 'relay')
        given = g.pick('named', 'val', 'lam', 'lambda')
        if relay == 'direct' and given in ('named', 'lambda'):
            given = g.pick('val', 'lam')
        near = g.pick(None, None, None, 'other', 'unrun', 'outside')
        # Who loops and who calls (#2372). Drawn from a copy of the stream,
        # so the other draws of a seed are the ones they were before.
        side = random.Random()
        side.setstate(g.rng.getstate())
        route = side.choice(('func', 'func', 'func', 'func', 'handed', 'inithanded', 'init',
                             'staticrelay', 'selfrelay', 'fieldrelay', 'lamrelay', 'varparam'))
        if relay == 'relay':
            route = 'func'
        if route in ('selfrelay', 'fieldrelay', 'varparam') and place != 'field':
            route = 'handed' if route != 'varparam' else 'lamrelay'
        if route == 'fieldrelay':
            items, quiet = 'vwrap.inner.xs', 'vwrap.inner.quiet'
        g.tag(where, place, op, relay, given, near or 'breaks')
        if route != 'func':
            g.tag(route)
        bind = {'bound': '    val g = f\n', 'relay': '    val g = f\n',
                'wrapped': '    val g = func(x: Int) {\n        f(x)\n    }\n', 'direct': ''}[relay]
        name = 'f' if relay == 'direct' else 'g'
        over = 'self.xs' if route in ('selfrelay', 'fieldrelay') else \
            'o.xs' if route == 'varparam' else items
        lead = 'vbag, ' if route == 'varparam' else ''
        call = {'handed': f'vrn.run({name})',
                'inithanded': f'val vk2 = VK2({name})\n        veat(vk2.n)'}.get(route, f'{name}(x)')
        if route == 'handed':
            g.tops.append('object VRn {\n    var n: Int\n    init() {\n        self.n = 0\n    }\n'
                          '    func run(k: func(Int) -> Void) {\n        k(0)\n    }\n}\n'
                          'var vrn = VRn()')
        elif route == 'inithanded':
            g.tops.append('object VK2 {\n    var n: Int\n    init(k: func(Int) -> Void) {\n'
                          '        self.n = 0\n        k(0)\n    }\n}')
        if near == 'unrun':
            loop = f'    for x in {over} {{\n        veat(x)\n    }}'
        elif near == 'outside':
            loop = f'    for x in {over} {{\n        veat(x)\n    }}\n    {name}(0)'
        else:
            loop = f'    for x in {over} {{\n        {call}\n    }}'
        run = 'veach'
        if route in ('selfrelay', 'fieldrelay'):
            # the loop is in a method of the object that has the list
            walk = '\n'.join(ind(x) for x in
                             ('func walk(f: func(Int) -> Void) {\n' + bind + loop + '\n}').split('\n'))
            relayed = ('    func over(f: func(Int) -> Void) {\n        self.walk(f)\n    }\n'
                       if route == 'selfrelay' else '')
            g.tops[bag_at] = ('object VBag {\n    var xs: [Int]\n    var quiet: [Int]\n    init() {\n'
                              '        self.xs = [1, 2, 3]\n        self.quiet = [4, 5, 6]\n    }\n'
                              + walk + '\n' + relayed + '}\nvar vbag = VBag()')
            run = 'vbag.over'
            if route == 'fieldrelay':
                g.tops.append('object VWrap {\n    var inner: VBag\n    init() {\n'
                              '        self.inner = VBag()\n    }\n'
                              '    func over(f: func(Int) -> Void) {\n        self.inner.walk(f)\n    }\n}\n'
                              'var vwrap = VWrap()')
                run = 'vwrap.over'
        elif route == 'init':
            body = '\n'.join(ind(x) for x in ('    self.n = 0\n' + bind + loop).split('\n'))
            g.tops.append('object VK {\n    var n: Int\n    init(f: func(Int) -> Void) {\n'
                          + body + '\n    }\n}')
            run = 'val vk = VK'
        elif route == 'varparam':
            g.tops.append('func veach(var o: VBag, f: func(Int) -> Void) {\n' + bind + loop + '\n}')
        else:
            g.tops.append('func veach(f: func(Int) -> Void) {\n' + bind + loop + '\n}')
        if route == 'lamrelay':
            g.tops.append('func vwrap(f: func(Int) -> Void) {\n'
                          '    veach(func(x: Int) {\n        f(x)\n    })\n}')
            run = 'vwrap'
        if route == 'staticrelay':
            g.tops.append('object VS {\n    var n: Int\n    init() {\n        self.n = 0\n    }\n'
                          '    static func over(f: func(Int) -> Void) {\n        veach(f)\n    }\n}')
            run = 'VS.over'
        if relay == 'relay':
            g.tops.append('func veach2(f: func(Int) -> Void) {\n    val h = veach\n    h(f)\n}')
            run = 'veach2'
        g.tops.append(f'func vchange() {{\n    {change_of(near)}\n}}')
        g.tops.append('func vchange_it(x: Int) {\n    vchange()\n}')
        if given == 'named':
            b.line(f'{run}({lead}vchange_it)')
        elif given == 'val':
            b.line('val vf = vchange_it')
            b.line(f'{run}({lead}vf)')
        elif given == 'lam':
            b.line('val vf = func(x: Int) {\n    vchange()\n}')
            b.line(f'{run}({lead}vf)')
        else:
            b.line(f'{run}({lead}func(x: Int) {{\n    vchange()\n}})')
        b.line(f'println("{{{items}.len()}}")')
        g.safe = near is not None
        g.must = False
        return b

    how = g.pick('val', 'val', 'alias', 'lam', 'lam', 'valarg', 'lamarg', 'runner', 'runner_lam',
                 'nested', 'callee', 'callee_named', 'callee_lam')
    near = g.pick(None, None, None, 'other', 'after', 'unrun')
    if near == 'unrun' and how in ('nested', 'callee', 'callee_named', 'callee_lam'):
        near = 'other'
    g.tag(where, place, op, how, near or 'breaks')
    g.tops.append(f'func vchange() {{\n    {change_of(near)}\n}}')
    unrun = near == 'unrun'
    lam = 'func() {\n    vchange()\n}'
    before, stmts = [], []
    if how == 'val':
        before = ['val vf = vchange']
        stmts = ['val vg = vf'] if unrun else ['vf()']
    elif how == 'alias':
        before = ['val vf = vchange', 'val vg = vf']
        stmts = ['val vh = vg'] if unrun else ['vg()']
    elif how == 'lam':
        before = [f'val vf = {lam}']
        stmts = ['val vg = vf'] if unrun else ['vf()']
    elif how == 'valarg':
        before = ['val vf = vchange']
        stmts = ['vkeep(vf)' if unrun else 'vrun(vf)']
    elif how == 'lamarg':
        before = [f'val vf = {lam}']
        stmts = ['vkeep(vf)' if unrun else 'vrun(vf)']
    elif how == 'runner':
        before = ['val vr = vkeep' if unrun else 'val vr = vrun']
        stmts = ['vr(vchange)']
    elif how == 'runner_lam':
        before = ['val vr = vkeep' if unrun else 'val vr = vrun']
        stmts = [f'vr({lam})']
    elif how == 'nested':
        before = [f'val vinner = {lam}', 'val vouter = func() {\n    vinner()\n}']
        stmts = ['vouter()']
    else:
        inner = {'callee': ['val vf = vchange', 'vf()'],
                 'callee_named': ['vrun(vchange)'],
                 'callee_lam': [f'val vf = {lam}', 'vrun(vf)']}[how]
        g.tops.append('func vwork() {\n' + '\n'.join(ind(x) for x in inner) + '\n}')
        stmts = ['vwork()']
    for x in before:
        b.line(x)
    b.open(f'for x in {items}')
    if near != 'after':
        for x in stmts:
            b.line(x)
    b.line('veat(x)')
    b.close()
    if near == 'after':
        for x in stmts:
            b.line(x)
    b.line(f'println("{{{items}.len()}}")')
    g.safe = near is not None
    g.must = False
    return b


def area_elempath(g):
    """A list inside an element of another list, changed under a loop over
    it (#1764).

    `kind` is what the outer list holds and where it is: `rows` (a list of
    lists), `objs` (a list of objects with a list field), `field` (that
    list in a field of an object), `fixed` (an array of fixed size of such
    objects). `shape` is how the inner list is iterated: `index`, `get`,
    `loopvar` (a field of the variable of a loop over the outer list),
    `callee` (a function runs what it is given in its loop over a global)
    and `method` (a method does, over a list of its receiver). `op` is the
    change: the outer list replaced, cleared, an element removed or popped,
    the element assigned, the inner list replaced or cleared.

    Every break aborts at the run-time check of the inner list on the first
    pass. Near misses (`g.safe`), which are exact: the same change of the
    twin list (`other`), after the loop (`after`), and the outer list grown
    (`push`), which moves the elements and ends none."""
    g.family = 'elempath'
    kind = g.pick('rows', 'objs', 'objs', 'field', 'fixed')
    shape = g.pick('index', 'index', 'get', 'loopvar', 'loopvar', 'callee', 'method')
    if kind == 'fixed' and shape in ('get', 'method'):
        shape = 'index'
    if kind == 'field' and shape == 'method':
        shape = 'loopvar'
    scope = 'global' if shape == 'callee' else g.pick('global', 'global', 'local')
    ops = ['replace', 'elem', 'inner_clear']
    if kind != 'fixed':
        ops += ['clear', 'remove', 'pop']
    if kind != 'rows':
        ops.append('inner_replace')
    op = g.pick(*ops)
    nears = [None, None, None, 'other', 'after']
    if kind != 'fixed' and shape != 'loopvar':
        nears.append('push')
    near = g.pick(*nears)

    rows = kind == 'rows'
    if not rows:
        g.tops.append('object EIn {\n    var list: [Int]\n    init() {\n        self.list = [1, 2, 3]\n    }\n}')
    elem_t = '[Int]' if rows else 'EIn'
    fresh = '[7, 8]' if rows else 'EIn()'
    two = '[[1, 2, 3], [4, 5, 6]]' if rows else '[EIn(), EIn()]'
    list_t = f'[{elem_t}; 2]' if kind == 'fixed' else f'[{elem_t}]'
    sub = '' if rows else '.list'
    g.tops.append('func ebeat(n: Int) {\n}')
    g.tops.append('func erun(f: func() -> Void) {\n    f()\n}')
    b = Body()

    # the outer list and its twin, as the scenario names them
    if shape == 'method':
        nested = g.pick(False, True)
        at = 1 if op == 'pop' and not nested else 0
        if nested:
            loop = f'for r in self.items {{\n            for x in r{sub} {{\n                f(x)\n            }}\n        }}'
        else:
            loop = f'for x in self.items[{at}]{sub} {{\n            f(x)\n        }}'
        g.tops.append(f'object EWalk {{\n    var items: {list_t}\n    var quiet: {list_t}\n    init() {{\n'
                      f'        self.items = {two}\n        self.quiet = {two}\n    }}\n'
                      f'    func each(f: func(Int) -> Void) {{\n        {loop}\n    }}\n}}')
        outer, twin = 'ew.items', 'ew.quiet'
        decl = 'var ew = EWalk()'
    elif kind == 'field':
        g.tops.append(f'object EOut {{\n    var ins: [EIn]\n    var quiet: [EIn]\n    init() {{\n'
                      f'        self.ins = {two}\n        self.quiet = {two}\n    }}\n}}')
        outer, twin = 'eout.ins', 'eout.quiet'
        decl = 'var eout = EOut()'
        at = 0
    else:
        outer, twin = 'eouter', 'equiet'
        decl = f'var eouter: {list_t} = {two}\nvar equiet: {list_t} = {two}'
        at = 0
    if shape != 'method':
        at = 1 if op == 'pop' and shape != 'loopvar' else 0
    if scope == 'global':
        g.tops.append(decl)
    else:
        for x in decl.split('\n'):
            b.line(x)

    target = twin if near == 'other' else outer
    if near == 'push':
        change = f'{outer}.push({fresh})'
    elif op == 'replace':
        change = f'{target} = {two if kind == "fixed" else "[]"}'
    elif op in ('clear', 'remove', 'pop'):
        # a near miss runs to its end: the twin may be popped more often
        # than it has elements
        change = f'{target}.clear()' if near == 'other' or op == 'clear' else \
                 f'{target}.remove({at})' if op == 'remove' else f'{target}.pop()'
    elif op == 'elem':
        change = f'{target}[{at}] = {fresh}'
    elif op == 'inner_replace':
        change = f'{target}[{at}].list = []'
    else:
        change = f'{target}[{at}]{sub}.clear()'

    if shape in ('callee', 'method'):
        given = g.pick('lambda', 'lambda', 'named', 'lambda_call') if scope == 'global' else 'lambda'
        if shape == 'callee':
            form = g.pick('index', 'get', 'loopvar')
            if kind == 'fixed' and form == 'get':
                form = 'index'
            if form == 'loopvar':
                if op == 'pop' or near == 'push':
                    form = 'index'
            if form == 'loopvar':
                loop = f'    for r in {outer} {{\n        for x in r{sub} {{\n            f(x)\n        }}\n    }}'
            else:
                it = f'{outer}.get({at})' if form == 'get' else f'{outer}[{at}]'
                loop = f'    for x in {it}{sub} {{\n        f(x)\n    }}'
            g.tops.append('func eeach(f: func(Int) -> Void) {\n' + loop + '\n}')
            run = 'eeach'
            g.tag(kind, shape, form, op, given, near or 'breaks')
        else:
            if nested and near == 'push':
                # the method's outer loop is over the list that grows
                change = f'{twin}.push({fresh})'
            run = 'ew.each'
            g.tag(kind, shape, 'nested' if nested else 'index', scope, op, given, near or 'breaks')
        inside = '' if near == 'after' else f'    {change}\n'
        if given == 'named':
            g.tops.append(f'func echange_it(x: Int) {{\n{inside}}}')
            b.line(f'{run}(echange_it)')
        elif given == 'lambda_call':
            g.tops.append(f'func echange() {{\n{inside}}}')
            b.line(f'{run}(func(x: Int) {{\n    echange()\n}})')
        else:
            b.line(f'{run}(func(x: Int) {{\n{inside}}})')
        if near == 'after':
            b.line(change)
        b.line('println("done")')
        g.safe = near is not None
        g.must = False
        return b

    depth = g.pick('body', 'body', 'callee', 'callee2', 'closure') if scope == 'global' else \
            g.pick('body', 'body', 'closure')
    if depth == 'closure' and kind == 'fixed' and scope == 'local':
        # a closure that changes a list inside an element of a captured
        # array of fixed size does not compile (#1768)
        depth = 'body'
    stmts = [change]
    if depth in ('callee', 'callee2'):
        g.tops.append(f'func ework() {{\n    {change}\n}}')
        if depth == 'callee2':
            g.tops.append('func ework2() {\n    ework()\n}')
        stmts = ['ework2()' if depth == 'callee2' else 'ework()']
    elif depth == 'closure':
        stmts = [f'erun(func() {{\n    {change}\n}})']
    g.tag(kind, shape, scope, op, depth, near or 'breaks')
    if shape == 'loopvar':
        b.open(f'for r in {outer}')
        b.open(f'for x in r{sub}')
    else:
        it = f'{outer}.get({at})' if shape == 'get' else f'{outer}[{at}]'
        b.open(f'for x in {it}{sub}')
    if near != 'after':
        for x in stmts:
            b.line(x)
    b.line('ebeat(x)')
    b.close()
    if shape == 'loopvar':
        b.close()
    if near == 'after':
        for x in stmts:
            b.line(x)
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    return b


def area_elemconst(g):
    """Two elements of one list with constant indices, one read by a loop
    and the other changed in its body (#3283).

    `root` is what the list is reached from (`local`, `global`, `self`, a
    `var` parameter), `deep` whether another list lies around it. The body
    clears the inner list at another constant index, which stops at the pin
    when it is the list the loop reads after all. A `mover` beside it,
    before or after, turns the outer list, itself, in a function or in a
    closure (a break: the second round changes the list of the loop at the
    latest), or the index is the same one. The near misses are exact: no
    mover, or one that names another list or moves nothing."""
    g.family = 'elemconst'
    root = g.pick('local', 'local', 'global', 'self', 'param')
    deep = g.chance(0.3)
    a = g.pick(0, 1)
    # what a near miss may do beside the change depends on the root: only
    # under a local does the body run other code
    near = ['none', 'none', 'read']
    if root == 'local':
        near += ['twin', 'callee_read', 'callee_twin', 'closure_twin']
    moves = ['reverse', 'if_reverse', 'swap', 'callee', 'same', 'same_name', 'var_index']
    if root in ('local', 'global'):
        moves.append('closure')
    safe = g.chance(0.5)
    mover = g.pick(*(near if safe else moves))
    first = g.chance(0.5)
    inner = '[[1, 2, 3], [4, 5, 6]]'
    two = f'[{inner}, {inner}]' if deep else inner
    typ = '[[[Int]]]' if deep else '[[Int]]'
    out = {'global': 'cg', 'self': 'self.cs'}.get(root, 'cs')
    lists = f'{out}[0]' if deep else out
    g.tops.append('func crun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('func cturn(var xs: [[Int]]) {\n    xs.reverse()\n}')
    g.tops.append('func ccount(xs: [Int]) -> Int {\n    return xs.len()\n}')
    body, index = [], str(1 - a)
    if mover == 'same':
        index = str(a)
    elif mover == 'same_name':
        g.tops.append(f'val CAT = {a}')
        index = 'CAT'
    elif mover == 'var_index':
        body += [f'var ci = {1 - a}', f'ci = {a}']
        index = 'ci'
    change = f'{lists}[{index}].clear()'
    beside = {
        'read': [f'cn += {lists}[{a}].len() + {lists}.len()'],
        'twin': ['ct.reverse()'],
        'callee_read': [f'cn += ccount({lists}[{a}])'],
        'callee_twin': ['cturn(ct)'],
        'closure_twin': ['crun(func() {', '    ct.reverse()', '})'],
        'reverse': [f'{lists}.reverse()'],
        'if_reverse': ['if cn >= 0 {', f'    {lists}.reverse()', '}'],
        'swap': [f'val cm = {lists}[0].copy()', f'{lists}.insert(0, cm)', f'{lists}.insert(0, cm)'],
        'callee': [f'cturn({lists})'],
        'closure': ['crun(func() {', f'    {lists}.reverse()', '})'],
    }.get(mover, [])
    if mover == 'swap':
        # one element more in front: index 1 is the list that was at 0
        beside = [f'{lists}.insert(0, [7, 8])']
        a = 0
        change = f'{lists}[1].clear()'
    body += beside + [change] if first else [change] + beside
    code = ['var cn = 0', f'for x in {lists}[{a}] {{'] + ['    ' + x for x in body] + \
           ['    cn += x', '}', 'println("{cn > 0}")']
    b = Body()

    def pad(n):
        return ''.join(' ' * n + x + '\n' for x in code)

    def lines(xs):
        for x in xs:
            b.line(x)

    if root == 'local':
        lines([f'var cs: {typ} = {two}', f'var ct: [[Int]] = {inner}'] + code +
              ['println("{ct.len()}")'])
    elif root == 'global':
        g.tops.append(f'var cg: {typ} = {two}')
        lines(code)
    elif root == 'param':
        g.tops.append(f'func cwalk(var cs: {typ}) {{\n{pad(4)}}}')
        lines([f'var ca: {typ} = {two}', 'cwalk(ca)'])
    else:
        g.tops.append(f'object CBook {{\n    var cs: {typ}\n    init() {{\n        self.cs = {two}\n'
                      f'    }}\n    func walk() {{\n{pad(8)}    }}\n}}')
        lines(['var ck = CBook()', 'ck.walk()'])
    b.line('println("done")')
    g.tag(root, 'deep' if deep else 'flat', mover, 'before' if first else 'after')
    g.safe = safe
    g.must = False
    return b


def area_elemwrite(g, view=False):
    """An element changed under the `for` loop that reads it (#1538).

    `elem` is what the list holds: `str`, `opt` (an optional string), `obj`
    (an object that owns a string, a list of numbers and a list of
    strings), `enum` (a string payload), `handle` (a `shared` object).
    `place` is the list: `local`, `global`, `field` (of a global object),
    `fixed` (a global array of fixed size), `bounded` (a global bounded
    vector). `change` is what is done to
    both elements, so that the loop variable is stale whichever it is:
    `elem` (assigned), `set`, `compound` (`+=` on a string), `part` (a
    string stored in it), `inner_replace` and `inner_push` (a list stored
    in it), `drain` (a bounded vector emptied). `via` is who does it: `body` (a statement of the loop body),
    `callee`, `callee2`, `method` (of the element, or of the object that
    owns the list), `var` (the element given to a `var` parameter),
    `closure` (a lambda given to a function that calls it).

    `g.expect`: `always` for a break written in the body, which `check`
    rejects without a flag (E0377); `checker` for a break made by something
    the body calls, which a default build accepts and the checker rejects:
    when it is run the loop variable is kept for the round and the run is
    clean, or stops at the pin when the element owns a list whose buffer
    the change frees or moves (`g.kept`, #2287). A loop over an array of
    fixed size or a bounded vector reads a copy that owns what it copied
    (#2136) and runs clean or stops at the pin in the same way (a break
    that is not kept reads freed memory, seen under valgrind:
    PF_BORROW_MEMCHECK); `safe` for a near miss, which every mode accepts
    and which runs clean. Near misses, which are exact: `other` (the twin
    list), `after` (after the loop), `plain` (a number stored in the
    element), `behind` (an element of a list stored in the element: the
    loop variable reads the buffer that list has now), `copy` (the loop is
    over a copy), `index` (the loop is over indices and reads the element
    where it is), `grow` (a bounded vector added to, which moves
    nothing).

    With `view` (the area `elemview`, #2204) the same program is drawn and
    then one thing more, `vk`: the loop is over a view of the list
    (`view`: `xs.view()`; `val`: a `val` bound to it; `slice`: a slice of
    it; `mutloop`: `xs.view_mut().as_view()`), or the loop is over the list
    and the element is assigned through a writable view of it (`wmut`).
    The always-on view check (E0370) answers a change of the source of a
    live view that names it, so under a loop over a view a break in the
    body is an error of every build with either code, the other breaks
    are made by a function the body calls, and a near miss that names the
    root of the viewed list is made by a function too."""
    g.family = 'elemwrite'
    elem = g.pick('str', 'str', 'obj', 'obj', 'obj', 'opt', 'enum', 'handle')
    place = g.pick('local', 'global', 'global', 'field', 'fixed', 'bounded')
    inplace = place in ('fixed', 'bounded')
    if inplace and elem == 'handle':
        elem = 'str'
    changes = ['elem', 'elem']
    if not inplace:
        changes.append('set')
    if place == 'bounded':
        changes += ['drain', 'drain']
    if elem == 'str':
        changes.append('compound')
    if elem == 'obj':
        changes += ['part', 'part', 'inner_replace', 'inner_push']
    change = g.pick(*changes)
    vias = ['body', 'body', 'body', 'closure']
    if place != 'local':
        vias += ['callee', 'callee', 'callee2']
    if change == 'elem' and elem != 'handle':
        # a `shared` handle element given to a `var` parameter does not
        # build (the C passes the handle, not its address)
        vias.append('var')
    if change in ('part', 'inner_push') or (place == 'field' and change in ('elem', 'set')):
        vias.append('method')
    via = g.pick(*vias)
    if via == 'closure' and inplace:
        # a closure that changes an element of a captured array of fixed
        # size is another subject (#1768)
        via = 'body'
    nears = [None, None, None, None, 'other', 'after', 'copy', 'index']
    if elem == 'obj':
        nears += ['plain', 'behind']
    if place == 'bounded':
        nears += ['grow', 'grow']
    near = g.pick(*nears)
    if near == 'copy' and inplace:
        near = 'other'
    if near == 'index' and change == 'drain':
        near = 'other'
    if near == 'grow':
        change = near
        if via in ('var', 'method'):
            via = 'body'
    if near in ('plain', 'behind'):
        change = near
        if via == 'var':
            via = 'body'
    vk = None
    if view:
        vk = g.pick('view', 'view', 'val', 'slice', 'mutloop', 'wmut', 'wmut')
        if vk == 'wmut' and (change != 'elem' or near not in (None, 'other', 'after')):
            vk = 'view'
        if near == 'index':
            near = 'other'
        if vk == 'wmut':
            if via not in ('body', 'callee', 'callee2'):
                via = 'body'
        elif near == 'copy' or near == 'after':
            if via not in ('body', 'callee', 'callee2'):
                via = 'body'
        elif near is None:
            # a break: in the body (E0370 or E0377), or by a function
            if via not in ('body', 'callee', 'callee2'):
                via = 'body' if place == 'local' else 'callee'
        elif place == 'local':
            # the view check would answer a statement that names the list
            near, via = 'other', 'body'
            if change in ('plain', 'behind', 'grow'):
                change = 'elem'
        elif near != 'other' or place == 'field' or via not in ('body', 'callee', 'callee2'):
            via = 'callee'

    g.tops.append('func ewname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    g.tops.append('func ewrun(f: func() -> Void) {\n    f()\n}')
    if elem == 'obj':
        g.tops.append('object EWIn {\n    var label: String\n    var list: [Int]\n'
                      '    var tags: [String]\n    var n: Int\n    init(i: Int) {\n'
                      '        self.label = ewname(i)\n        self.list = [i, i + 1]\n'
                      '        self.tags = [ewname(i)]\n        self.n = i\n    }\n'
                      '    func rename(i: Int) {\n        self.label = ewname(i)\n    }\n'
                      '    func grow() {\n        for k in range(40) {\n'
                      '            self.list.push(k)\n        }\n    }\n'
                      '    func count(i: Int) {\n        self.n = i\n    }\n'
                      '    func retag(i: Int) {\n        self.tags[0] = ewname(i)\n    }\n}')
    if elem == 'enum':
        g.tops.append('enum EWSlot { Full(String), Empty }')
        g.tops.append('func ewshow(s: EWSlot) -> String {\n    match s {\n'
                      '        EWSlot.Full(t) -> { return t.upper() }\n'
                      '        EWSlot.Empty -> { return "empty" }\n    }\n}')
    if elem == 'handle':
        g.tops.append('object EWBox {\n    var s: String\n    init(s: String) {\n'
                      '        self.s = s\n    }\n}')
    elem_t = {'str': 'String', 'opt': 'String?', 'obj': 'EWIn', 'enum': 'EWSlot',
              'handle': 'shared EWBox'}[elem]

    def fresh(i):
        return {'str': f'ewname({i})', 'opt': f'ewname({i})', 'obj': f'EWIn({i})',
                'enum': f'EWSlot.Full(ewname({i}))', 'handle': f'shared EWBox(ewname({i}))'}[elem]

    two = f'[{fresh(1)}, {fresh(2)}]'
    list_t = (f'[{elem_t}; 2]' if place == 'fixed' else f'[{elem_t}; <=4]' if place == 'bounded'
              else f'[{elem_t}]')
    b = Body()
    if place == 'field':
        owner_methods = ''
        if via == 'method' and change in ('elem', 'set'):
            st = [f'self.items[{k}] = {fresh(7 + k)}' if change == 'elem'
                  else f'self.items.set({k}, {fresh(7 + k)})' for k in (0, 1)]
            qt = [x.replace('self.items', 'self.quiet') for x in st]
            owner_methods = ('    func touch() {\n' + '\n'.join('        ' + x for x in st) + '\n    }\n'
                             '    func touch_quiet() {\n' + '\n'.join('        ' + x for x in qt)
                             + '\n    }\n')
        g.tops.append(f'object EWBook {{\n    var items: {list_t}\n    var quiet: {list_t}\n'
                      f'    init() {{\n        self.items = {two}\n        self.quiet = {two}\n'
                      f'    }}\n{owner_methods}}}')
        g.tops.append('var ewb = EWBook()')
        outer, twin = 'ewb.items', 'ewb.quiet'
    else:
        outer, twin = 'ewxs', 'ewquiet'
        decl = f'var ewxs: {list_t} = {two}\nvar ewquiet: {list_t} = {two}'
        if place == 'local':
            for x in decl.split('\n'):
                b.line(x)
        else:
            g.tops.append(decl)
    target = twin if near == 'other' else outer

    def stmts_of(t):
        if change == 'drain':
            # the loop runs twice: a second pair of pops would stop on its own
            return [g.pick(f'{t}.clear()', f'if {t}.len() > 1 {{\n    {t}.pop()\n    {t}.pop()\n}}')]
        if change == 'grow':
            return [f'if {t}.len() < 4 {{\n    {t}.push({fresh(7)})\n}}']
        out = []
        for k in (0, 1):
            e = f'{t}[{k}]'
            if change == 'elem' and vk == 'wmut':
                out.append(f'{t}.view_mut()[{k}] = {fresh(7 + k)}')
            elif change == 'elem':
                out.append(f'{e} = {fresh(7 + k)}')
            elif change == 'set':
                out.append(f'{t}.set({k}, {fresh(7 + k)})')
            elif change == 'compound':
                out.append(f'{e} += " and more text, so that it has to move"')
            elif change == 'part':
                out.append(f'{e}.label = ewname({7 + k})')
            elif change == 'inner_replace':
                out.append(f'{e}.list = [7, 8, 9]')
            elif change == 'inner_push':
                out.append(f'for k in range(40) {{\n    {e}.list.push(k)\n}}')
            elif change == 'plain':
                out.append(f'{e}.n = {7 + k}')
            else:
                out.append(f'{e}.tags[0] = ewname({7 + k})')
        return out

    direct = stmts_of(target)
    if via == 'body':
        stmts = direct
    elif via in ('callee', 'callee2'):
        g.tops.append('func ewwork() {\n' + '\n'.join(ind(x) for x in direct) + '\n}')
        if via == 'callee2':
            g.tops.append('func ewwork2() {\n    ewwork()\n}')
        stmts = ['ewwork2()' if via == 'callee2' else 'ewwork()']
    elif via == 'closure':
        stmts = ['ewrun(func() {\n' + '\n'.join(ind(x) for x in direct) + '\n})']
    elif via == 'var':
        g.tops.append(f'func ewset(var e: {elem_t}, i: Int) {{\n    e = {fresh("i")}\n}}')
        stmts = [f'ewset({target}[{k}], {7 + k})' for k in (0, 1)]
    elif change in ('elem', 'set'):
        stmts = ['ewb.touch_quiet()' if near == 'other' else 'ewb.touch()']
    elif change == 'part':
        stmts = [f'{target}[{k}].rename({7 + k})' for k in (0, 1)]
    elif change == 'plain':
        stmts = [f'{target}[{k}].count({7 + k})' for k in (0, 1)]
    elif change == 'behind':
        stmts = [f'{target}[{k}].retag({7 + k})' for k in (0, 1)]
    else:
        stmts = [f'{target}[{k}].grow()' for k in (0, 1)]

    def read(v):
        if elem == 'str':
            return [f'println({v}.upper())']
        if elem == 'opt':
            return [f'if {v} != null {{\n    println({v}.upper())\n}}']
        if elem == 'enum':
            return [f'println(ewshow({v}))']
        if elem == 'handle':
            return [f'println({v}.s.upper())']
        if change in ('inner_replace', 'inner_push'):
            return [f'println("{{{v}.list[1]}}")']
        if change == 'behind':
            return [f'println({v}.tags[0].upper())']
        return [f'println({v}.label.upper())']

    g.tag(elem, place, change, via, near or 'breaks')
    if vk:
        g.tag('vk_' + vk)
    if near == 'index':
        b.open(f'for i in range({outer}.len())')
        for x in stmts:
            b.line(x)
        if elem == 'opt':
            # a null check narrows a binding, not an element
            b.line(f'val ewcur = {outer}[i]')
        for x in read('ewcur' if elem == 'opt' else f'{outer}[i]'):
            b.line(x)
        b.close()
    else:
        over = outer
        if near == 'copy':
            over = f'{outer}.copy()'
            if vk and vk != 'wmut':
                b.line(f'val ewcopy = {outer}.copy()')
                over = 'ewcopy'
        if vk == 'view':
            over += '.view()'
        elif vk == 'val':
            b.line(f'val ewview = {over}.view()')
            over = 'ewview'
        elif vk == 'slice':
            over += '.view().slice(0, 2)'
        elif vk == 'mutloop':
            over += '.view()' if near == 'copy' else '.view_mut().as_view()'
        b.open(f'for x in {over}')
        if near != 'after':
            for x in stmts:
                b.line(x)
        for x in read('x'):
            b.line(x)
        b.close()
        if near == 'after':
            for x in stmts:
                b.line(x)
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'always' if via == 'body' else 'checker'
    # The generated code keeps the loop variable for the round when the body
    # can run code that reaches the list (#2136 decision A, #2287), so a
    # break made by something the body calls runs clean in a build without
    # the checker, or stops at the pin of a list the element owns (settle).
    # An array of fixed size and a bounded vector are looped over as a
    # copy, and that copy owns what it copied (#2136): a count for a
    # string, an optional one and an enum with a string payload, and for
    # an object that owns a list (`obj`) the counts and a pin on each
    # buffer, which stops a change that frees or moves one.
    g.kept = True
    # A change that names the source of a live view is E0370 before it is E0377.
    g.view_loop = bool(vk) and vk != 'wmut'
    return b


def area_elemroute(g):
    """An element changed under the `for` loop that reads it, by a route the
    rule of #1538 does not read (#2135).

    `route` is who changes the element and where the list is:
    `shared_body` (a `shared` list kept in a field, the change a statement
    of the body of the loop: an error of every build), `shared_method`
    (the same list, changed by a method of the object that has the field),
    `iface` (a global list, changed by a method called through an
    interface), `fnfield` (a global list, changed by a function value read
    out of a field), `fnlist` (the same, read out of a list). `elem` is
    `str` or `obj`; `change` is `elem`, `set`, `compound` (`+=` on a
    string), `part` (a string stored in the element), `inner_replace` and
    `inner_push` (a list stored in it).

    `g.expect` as in area_elemwrite: `always`, `checker` (a default build
    accepts it, the checker rejects it, and it read freed memory under
    valgrind until the round kept the element, #2287: it now runs clean, or
    stops at the pin when the element owns a list the change frees or
    moves) or `safe`. Near misses, which are exact: `other` (the twin
    list, for `iface`: two `shared` handles of one type may hold the same
    list, so the twin of a `shared` list is none), `after` (after the
    loop), `before` (the loop variable is read before the change and not
    after it: the next round reads its own element), `plain` (a number
    stored in the element), `behind` (an element of a list stored in the
    element). A function value may change anything a reference reaches, so
    for those routes only `after` and `before` are near misses.

    For `iface`, `via` is how the loop gets to the method: `direct`,
    `callee` (a function the loop calls makes the call through the
    interface) or `outer` (a method called through a second interface
    does). `grows`: the method also adds to the list on a path that is not
    taken, so that its list of changes names the list before the element.
    Neither changes what is expected."""
    g.family = 'elemwrite'
    elem = g.pick('str', 'str', 'obj', 'obj')
    route = g.pick('shared_body', 'shared_body', 'shared_method', 'shared_method',
                   'iface', 'iface', 'iface', 'fnfield', 'fnfield', 'fnlist')
    changes = ['elem', 'elem', 'set']
    if elem == 'str':
        changes.append('compound')
    else:
        changes += ['part', 'part', 'inner_replace', 'inner_push']
    change = g.pick(*changes)
    nears = [None, None, None, None, 'after']
    if route != 'shared_body':
        nears += ['before', 'before']
    if route in ('shared_body', 'shared_method', 'iface'):
        if elem == 'obj':
            nears += ['plain', 'behind']
    if route == 'iface':
        nears += ['other', 'other']
    near = g.pick(*nears)
    if near in ('plain', 'behind'):
        change = near

    g.tops.append('func ername(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    if elem == 'obj':
        g.tops.append('object ERIn {\n    var label: String\n    var list: [Int]\n'
                      '    var tags: [String]\n    var n: Int\n    init(i: Int) {\n'
                      '        self.label = ername(i)\n        self.list = [i, i + 1]\n'
                      '        self.tags = [ername(i)]\n        self.n = i\n    }\n}')
    elem_t = 'String' if elem == 'str' else 'ERIn'

    def fresh(i):
        return f'ername({i})' if elem == 'str' else f'ERIn({i})'

    two = f'[{fresh(1)}, {fresh(2)}]'

    def stmts_of(t):
        out = []
        for k in (0, 1):
            e = f'{t}[{k}]'
            if change == 'elem':
                out.append(f'{e} = {fresh(7 + k)}')
            elif change == 'set':
                out.append(f'{t}.set({k}, {fresh(7 + k)})')
            elif change == 'compound':
                out.append(f'{e} += " and more text, so that it has to move"')
            elif change == 'part':
                out.append(f'{e}.label = ername({7 + k})')
            elif change == 'inner_replace':
                out.append(f'{e}.list = [7, 8, 9]')
            elif change == 'inner_push':
                out.append(f'for k in range(40) {{\n    {e}.list.push(k)\n}}')
            elif change == 'plain':
                out.append(f'{e}.n = {7 + k}')
            else:
                out.append(f'{e}.tags[0] = ername({7 + k})')
        return out

    def read(v):
        if elem == 'str':
            return f'println({v}.upper())'
        if change in ('inner_replace', 'inner_push'):
            return f'println("{{{v}.list[1]}}")'
        if change == 'behind':
            return f'println({v}.tags[0].upper())'
        return f'println({v}.label.upper())'

    b = Body()
    shared = route in ('shared_body', 'shared_method')
    if shared:
        which = 'lines'
        method = ''
        if route == 'shared_method':
            method = ('    func redo() {\n' +
                      '\n'.join('        ' + ind(x, 2) for x in stmts_of(f'self.{which}')) + '\n    }\n')
        g.tops.append(f'object ERLog {{\n    var lines: shared [{elem_t}]\n'
                      f'    var quiet: shared [{elem_t}]\n    init() {{\n'
                      f'        self.lines = shared {two}\n        self.quiet = shared {two}\n'
                      f'    }}\n{method}}}')
        b.line('var erl = ERLog()')
        outer = 'erl.lines'
        stmts = stmts_of(f'erl.{which}') if route == 'shared_body' else ['erl.redo()']
    else:
        g.tops.append(f'var erxs: [{elem_t}] = {two}\nvar erquiet: [{elem_t}] = {two}')
        outer = 'erxs'
        work = '\n'.join(ind(x) for x in stmts_of('erquiet' if near == 'other' else 'erxs'))
        if route == 'iface':
            g.tops.append('interface ERChange {\n    func go() -> Void\n}')
            via = g.pick('direct', 'direct', 'callee', 'callee', 'outer')
            grows = g.pick(False, False, True)
            if grows:
                target = 'erquiet' if near == 'other' else 'erxs'
                work = f'    if self.k > 5 {{\n        {target}.push({fresh(3)})\n    }}\n' + work
            g.tops.append('object ERSwap impl ERChange {\n    var k: Int\n    init() {\n'
                          '        self.k = 1\n    }\n    func go() -> Void {\n    '
                          + ind(work) + '\n    }\n}')
            if via == 'direct':
                b.line('var erc: ERChange = ERSwap()')
                stmts = ['erc.go()']
            elif via == 'callee':
                g.tops.append('func errelay(var c: ERChange) {\n    c.go()\n}')
                b.line('var erc: ERChange = ERSwap()')
                stmts = ['errelay(erc)']
            else:
                g.tops.append('interface EROuter {\n    func run() -> Void\n}')
                g.tops.append('object ERRunner impl EROuter {\n    var c: ERChange\n    init() {\n'
                              '        self.c = ERSwap()\n    }\n    func run() -> Void {\n'
                              '        self.c.go()\n    }\n}')
                b.line('var ero: EROuter = ERRunner()')
                stmts = ['ero.run()']
            g.tag(via, 'grows' if grows else 'fixed')
        else:
            g.tops.append('func erwork() {\n' + work + '\n}')
            if route == 'fnfield':
                g.tops.append('object ERHook {\n    var f: func() -> Void\n'
                              '    init(f: func() -> Void) {\n        self.f = f\n    }\n}')
                b.line('val erh = ERHook(erwork)')
                stmts = ['erh.f()']
            else:
                b.line('val erfs: [func() -> Void] = [erwork]')
                stmts = ['erfs[0]()']
    g.tag(route, elem, change, near or 'breaks')
    b.open(f'for x in {outer}')
    if near == 'before':
        b.line(read('x'))
    if near != 'after':
        for x in stmts:
            b.line(x)
    if near != 'before':
        b.line(read('x'))
    b.close()
    if near == 'after':
        for x in stmts:
            b.line(x)
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'always' if route == 'shared_body' else 'checker'
    g.view_loop = False
    # every list of this area is a growable list: built without the rule,
    # the round keeps its element (#2287), as in area_elemwrite
    g.kept = True
    return b


def area_viewread(g, routes=False):
    """A view read after a function that was called changed what it is a
    view of (#2228). A view pins and retains nothing; the always-on check
    (E0370) sees a change that names the source, and the checker holds the
    view from where it is taken to its last read against what a callee
    does.

    `src` is what the view is of: `list` (a global list of strings), `nums`
    (a global list of numbers),
    `field` (a list in a global object), `text` (the bytes of a global
    String), `infixed` (an array of fixed size in an element of a global
    list), `intext` (a String of two bytes in such an element, stored where
    it sits: built at run time, since the bytes of a literal are static
    data and stay where they are, #2714), `inlong` (a String on the heap in such an element), `inner`
    (a list in such an element), `bounded` (a global bounded vector of
    strings). `change` is what ends it: the list `grow`s, is `clear`ed or
    `replace`d, the object around it is replaced (`around`), the String is
    assigned (`assign`), the list around the element grows (`outer_grow`)
    or loses it (`outer_clear`), the bounded vector is drained (`drain`). A
    list or a bounded vector that is `clear`ed or drained is rejected too
    and reads no freed memory (`g.stale_only`: the slots are zeroed, #2772,
    and the view reads an element that is no longer there).
    `vk` is the view: bound to a `val`, a `var` assigned on a branch
    (`var2`), a `slice`, a parameter of a function that makes the call and
    reads it (`param`), looped over with the call in the body (`loop`).
    `via` is who makes the change: `callee`, `callee2`, a `method`, a
    `closure` given to a function that runs it, the function `given` by
    name, an `init`, an `init` that runs the lambda it is given
    (`init_runs`), and with a view parameter also `stmt` (the statements
    are the reader's own, and the call that gives it the view is the one
    that knows) and `beside` (the reader runs a function it is given
    beside the view). The list changes `spare` (room is made in it) and
    `free` are a growable list's.

    `g.expect`: `checker` for a break, which a default build accepts, the
    checker rejects (E0377) and which reads freed memory when it runs
    (PF_BORROW_MEMCHECK); `safe` for a near miss, accepted in every mode
    and clean: `before` (the view is read before the call only), `other`
    (the twin of the source is changed), `retake` (the view is taken again
    after the call), `inplace` (an element or an array of fixed size is
    given another value where it sits, the list around the inner list
    grows, the bounded vector is added to: nothing the view reads moves).

    With `routes` (the area `viewroute`, #2376) the change is made by a
    route that has no one body to read where the call is written. `route`:
      - a method called through an interface, where the view is held
        (`iface`), in a callee (`iface_callee`), or in an implementation of
        a second interface (`iface_outer`);
      - a function value of an origin the code does not show: read out of
        a field (`fnfield`), out of a list (`fnelem`), out of a `var`
        (`fnvar`), run by a callee (`fn_callee`) or by a function that is
        given by name (`fn_named`), or one the view is given to
        (`field_view`);
      - a function given beside the view to a function the reader was
        given: `value_named` and `value_lambda` (the view is live across
        `run(f)`), `given_fn` (`g(v, vrwork)`), and `bound` (a closure bound
        to a `val` hands the function it was given to the reader).
    The interface routes and the functions given by name are exact: every
    near miss is accepted. What a function value read out of storage
    changes is not known, so with one the twin and the change in place are
    rejected as well, and run clean (`g.stale_only`); so is a view given to
    one that reads it before the change only."""
    g.family = 'elemwrite'
    src = g.pick('list', 'list', 'nums', 'field', 'text', 'text', 'infixed', 'intext', 'inlong',
                 'inner', 'bounded')
    near = g.pick(None, None, None, None, None, 'before', 'other', 'retake', 'inplace')
    vk = g.pick('val', 'val', 'var2', 'slice', 'param', 'loop')
    via = g.pick('callee', 'callee', 'callee2', 'method', 'closure', 'given', 'init', 'init_runs',
                 'stmt', 'beside')
    route = hr = gk = None
    if routes == 'given':
        # the area `viewgivenfn` (#2570): the reader is a function that is
        # given a function, and is reached through a function value
        route, via = 'given', 'callee'
        hr = g.pick('param', 'param', 'chain', 'field', 'field', 'elem', 'var', 'result',
                    'param_stored', 'giver_stored', 'stage', 'stage_holder')
        gk = g.pick('named', 'named', 'lambda', 'param', 'stored')
        near = g.pick(None, None, None, None, None, 'before', 'other', 'inplace', 'idle')
        vk = g.pick('val', 'val', 'var2', 'slice')
        if hr in ('param_stored', 'giver_stored', 'stage') and gk in ('param', 'stored'):
            gk = 'named'
        if hr == 'stage_holder':
            gk = 'named'
    elif routes:
        route = g.pick('iface', 'iface', 'iface_callee', 'iface_outer', 'fnfield', 'fnfield',
                       'fnelem', 'fnvar', 'fn_callee', 'fn_named', 'field_view', 'value_named',
                       'value_lambda', 'given_fn', 'bound')
        via = 'beside' if route == 'given_fn' else 'callee'

    top(g, 'func vrname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    top(g, 'func vrrun(f: func() -> Void) {\n    f()\n}')
    top(g, 'func vrflag() -> Bool {\n    return true\n}')
    top(g, 'object VRIn {\n    var arr: [Int; 3]\n    var list: [Int]\n    var tag: String\n'
           '    var long: String\n    init(i: Int) {\n        self.arr = [i, i + 1, i + 2]\n'
           '        self.list = [i, i + 1, i + 2]\n        self.tag = "t{i % 10}"\n'
           '        self.long = vrname(i)\n    }\n}')
    top(g, 'object VRCfg {\n    var title: String\n    var rows: [String]\n    init(i: Int) {\n'
           '        self.title = vrname(i)\n        self.rows = [vrname(i), vrname(i + 1)]\n    }\n}')

    # the root R of the source and of its twin, what the view is taken of,
    # the type of its elements, and the changes that end it
    if src == 'list':
        decl, of, elem = 'var {R}: [String] = [vrname(1), vrname(2)]', '{R}', 'String'
        changes = {'grow': 'for k in range(64) {\n    {R}.push(vrname(k))\n}',
                   'clear': '{R}.clear()', 'replace': '{R} = [vrname(7)]', 'free': '{R}.free()'}
        inplace = '{R}[0] = vrname(9)'
    elif src == 'nums':
        decl, of, elem = 'var {R}: [Int] = [1, 2, 3]', '{R}', 'Int'
        changes = {'grow': 'for k in range(4000) {\n    {R}.push(k)\n}',
                   'spare': 'println("{{R}.spare(4000).len()}")', 'free': '{R}.free()',
                   'replace': '{R} = [7, 8]'}
        inplace = '{R}[0] = 9'
    elif src == 'field':
        decl, of, elem = 'var {R}: VRCfg = VRCfg(1)', '{R}.rows', 'String'
        changes = {'grow': 'for k in range(64) {\n    {R}.rows.push(vrname(k))\n}',
                   'replace': '{R}.rows = [vrname(7)]', 'around': '{R} = VRCfg(5)'}
        inplace = '{R}.rows[0] = vrname(9)\n{R}.title = vrname(8)'
    elif src == 'text':
        decl, of, elem = 'var {R}: String = vrname(3)', '{R}', 'UInt8'
        changes = {'assign': '{R} = vrname(4)'}
        inplace = None
    elif src in ('infixed', 'intext', 'inlong', 'inner'):
        decl = 'var {R}: [VRIn] = [VRIn(1), VRIn(4)]'
        grow = 'for k in range(200) {\n    {R}.push(VRIn(k))\n}'
        if src == 'infixed':
            of, elem = '{R}[0].arr', 'Int'
            changes = {'outer_grow': grow, 'replace': '{R} = [VRIn(9)]'}
            inplace = '{R}[0].arr = [7, 8, 9]'
        elif src == 'intext':
            of, elem = '{R}[0].tag', 'UInt8'
            changes = {'outer_grow': grow}
            inplace = None
        elif src == 'inlong':
            of, elem = '{R}[0].long', 'UInt8'
            changes = {'assign': '{R}[0].long = vrname(8)', 'outer_clear': '{R}.clear()'}
            inplace = None
        else:
            of, elem = '{R}[0].list', 'Int'
            changes = {'grow': 'for k in range(64) {\n    {R}[0].list.push(k)\n}',
                       'outer_clear': '{R}.clear()', 'replace': '{R} = [VRIn(9)]'}
            inplace = grow
    else:
        decl = 'var {R}: [String; <=4] = [vrname(1), vrname(2), vrname(3)]'
        of, elem = '{R}', 'String'
        changes = {'drain': '{R}.pop()\n{R}.pop()\n{R}.pop()', 'clear': '{R}.clear()'}
        inplace = '{R}.push(vrname(5))'
    text = elem == 'UInt8'
    if near == 'inplace' and inplace is None:
        near = 'other'
    change = g.pick(*sorted(changes))
    if text and vk == 'slice':
        vk = 'val'
    if near == 'retake':
        vk = 'var'
        # the view taken again is read at [0]: the source may not be emptied
        full = [c for c in sorted(changes) if c not in ('clear', 'outer_clear', 'drain', 'free')]
        if full:
            change = g.pick(*full)
        else:
            near = 'other'
    if near == 'other' and vk == 'var2':
        # the `var` is a view of the twin on the other branch
        vk = 'val'
    if via in ('stmt', 'beside'):
        # the reader is the function that is given the view
        if near in (None, 'other', 'before', 'inplace'):
            vk = 'param'
        else:
            via = 'callee'
    if near in ('before', 'inplace') and vk == 'loop':
        # the variable of a loop over a view is a copy of the element: the
        # rule of #2204 holds that one
        vk = 'val'
    if route == 'given_fn' and via != 'beside':
        route = 'iface'
    if route == 'field_view':
        # the view is given to the function value, which is the reader
        if near == 'retake':
            route = 'fnfield'
        else:
            vk = 'param'
    if route in ('value_named', 'value_lambda', 'bound') and vk in ('param', 'loop'):
        # the view is taken in the function that is given the function
        vk = 'val'
    if route in ('fnfield', 'fnelem', 'fnvar', 'fn_callee', 'fn_named') and vk == 'loop' and \
            src in ('list', 'nums', 'field', 'inner'):
        # a loop over a view of a growable list made in the loop header is
        # the loop over the list (#2357): a function value read out of
        # storage is held against it as against that loop, which is the
        # rule of another area (the fixtures for_view_list_*_panics pin it)
        vk = 'val'
    top(g, decl.replace('{R}', 'vrsrc'))
    top(g, decl.replace('{R}', 'vrtwin'))
    take = (of.replace('{R}', 'vrsrc') + ('.bytes()' if text else '.view()'))
    twin = (of.replace('{R}', 'vrtwin') + ('.bytes()' if text else '.view()'))
    what = inplace if near == 'inplace' else changes[change]
    work = what.replace('{R}', 'vrtwin' if near == 'other' else 'vrsrc')
    if near == 'idle':
        work = 'println("idle")'
    top(g, 'func vrwork() {\n    ' + ind(work) + '\n}')
    setup = []
    hook = ('object VRHook {\n    var f: func() -> Void\n    init(f: func() -> Void) {\n'
            '        self.f = f\n    }\n}')
    step = ('interface VRStep {\n    func run() -> Void\n}\n'
            'object VRSwap impl VRStep {\n    var n: Int\n    init() {\n        self.n = 1\n    }\n'
            '    func run() -> Void {\n        self.n += 1\n        vrwork()\n    }\n}')
    if route in ('iface', 'iface_callee', 'iface_outer'):
        top(g, step)
        if route == 'iface':
            setup = ['var vrs: VRStep = VRSwap()']
            call = 'vrs.run()'
        elif route == 'iface_callee':
            top(g, 'func vrrelay(var s: VRStep) {\n    s.run()\n}')
            setup = ['var vrs: VRStep = VRSwap()']
            call = 'vrrelay(vrs)'
        else:
            top(g, 'interface VROuter {\n    func go() -> Void\n}\n'
                   'object VRRunner impl VROuter {\n    var s: VRStep\n    init() {\n'
                   '        self.s = VRSwap()\n    }\n    func go() -> Void {\n'
                   '        self.s.run()\n    }\n}')
            setup = ['var vro: VROuter = VRRunner()']
            call = 'vro.go()'
    elif route in ('fnfield', 'fn_callee'):
        top(g, hook)
        setup = ['val vrh = VRHook(vrwork)']
        call = 'vrh.f()'
        if route == 'fn_callee':
            top(g, 'func vrfire(h: VRHook) {\n    h.f()\n}')
            call = 'vrfire(vrh)'
    elif route == 'fnelem':
        setup = ['val vrfs: [func() -> Void] = [vrwork]']
        call = 'vrfs[0]()'
    elif route == 'fnvar':
        setup = ['var vrf = vrwork']
        call = 'vrf()'
    elif route == 'fn_named':
        top(g, hook)
        top(g, 'func vrnamed() {\n    val h = VRHook(vrwork)\n    h.f()\n}')
        call = 'vrrun(vrnamed)'
    elif route == 'field_view':
        call = 'vrwork()'
    elif route == 'value_named':
        call = 'run(vrwork)'
    elif route == 'value_lambda':
        call = 'run(func() {\n    vrwork()\n})'
    elif route in ('bound', 'given'):
        call = 'f()'
    elif via == 'callee':
        call = 'vrwork()'
    elif via == 'callee2':
        top(g, 'func vrwork2() {\n    vrwork()\n}')
        call = 'vrwork2()'
    elif via == 'method':
        top(g, 'object VRDoer {\n    var n: Int\n    init(n: Int) {\n        self.n = n\n    }\n'
               '    func run() {\n        self.n += 1\n        vrwork()\n    }\n}')
        setup = ['var vrd = VRDoer(0)']
        call = 'vrd.run()'
    elif via == 'closure':
        call = 'vrrun(func() {\n    vrwork()\n})'
    elif via == 'given':
        call = 'vrrun(vrwork)'
    elif via == 'init_runs':
        top(g, 'object VRRuns {\n    var n: Int\n    init(f: func() -> Void) {\n        self.n = 1\n'
               '        f()\n    }\n}')
        call = 'val vrr = VRRuns(func() {\n    vrwork()\n})\nprintln("{vrr.n}")'
    elif via == 'stmt':
        call = work
    elif via == 'beside':
        call = 'f()'
    else:
        top(g, 'object VRMake {\n    var n: Int\n    init(n: Int) {\n        self.n = n\n'
               '        vrwork()\n    }\n}')
        call = 'val vrm = VRMake(1)\nprintln("{vrm.n}")'

    def read(v):
        return f'println({v}[0].upper())' if elem == 'String' else f'println("{{{v}[0]}}")'

    def use(b, v):
        """the call and the reads around it, of the view named `v`"""
        for x in setup:
            b.line(x)
        if near == 'before':
            b.line(read(v))
            b.line(call)
        elif near == 'retake':
            b.line(read(v))
            b.line(call)
            b.line(f'{v} = {take}')
            b.line(read(v))
        else:
            b.line(call)
            b.line(read(v))

    if route == 'given':
        g.tag('viewgivenfn', hr, gk, src, change, vk, near or 'breaks')
    elif route:
        g.tag('viewroute', route, src, change, vk, near or 'breaks')
    else:
        g.tag('viewread', src, change, vk, via, near or 'breaks')
    b = Body()
    if vk == 'param':
        inner = Body()
        use(inner, 'v')
        vt = 'Bytes' if text else f'View[{elem}]'
        if route == 'given_fn':
            top(g, f'func vrread(v: {vt}, f: func() -> Void) {{\n' + '\n'.join(inner.lines) + '\n}')
            top(g, f'func vrcallit(g: func({vt}, func() -> Void) -> Void, v: {vt}) {{\n'
                   '    g(v, vrwork)\n}')
            b.line(f'vrcallit(vrread, {take})')
        elif route == 'field_view':
            top(g, f'func vrread(v: {vt}) {{\n' + '\n'.join(inner.lines) + '\n}')
            top(g, f'object VRShow {{\n    var cb: func({vt}) -> Void\n'
                   f'    init(f: func({vt}) -> Void) {{\n        self.cb = f\n    }}\n}}')
            b.line('val vrsh = VRShow(vrread)')
            b.line(f'vrsh.cb({take})')
        elif via == 'beside':
            top(g, f'func vrread(v: {vt}, f: func() -> Void) {{\n' + '\n'.join(inner.lines) + '\n}')
            b.line(f'vrread({take}, vrwork)')
        else:
            top(g, f'func vrread(v: {vt}) {{\n' + '\n'.join(inner.lines) + '\n}')
            b.line(f'vrread({take})')
    elif vk == 'loop':
        for x in setup:
            b.line(x)
        b.open(f'for x in {take}')
        b.line(call)
        b.line('println(x.upper())' if elem == 'String' else 'println("{x}")')
        b.close()
    else:
        if vk == 'val':
            b.line(f'val vw = {take}')
        elif vk == 'slice':
            b.line(f'val vw = {take}.slice(0, 1)')
        elif vk == 'var':
            b.line(f'var vw = {take}')
        else:
            b.line(f'var vw = {twin}')
            b.open('if vrflag()')
            b.line(f'vw = {take}')
            b.close()
        use(b, 'vw')
    if route in ('value_named', 'value_lambda', 'bound'):
        # the statements so far are those of a function that is given a
        # function, and the body of the program calls it
        if route == 'bound':
            top(g, 'func vrhost(f: func() -> Void) {\n' + '\n'.join(b.lines) + '\n}')
            top(g, 'func vrtop(f: func() -> Void) {\n    val h = func() {\n        vrhost(f)\n'
                   '    }\n    h()\n}')
            b = Body()
            b.line('vrtop(vrwork)')
        else:
            top(g, 'func vrhost(run: func(func() -> Void) -> Void) {\n' + '\n'.join(b.lines)
                   + '\n}')
            b = Body()
            b.line('vrhost(vrrun)')
    if route == 'given':
        # the statements so far are those of the function that holds the
        # view while it runs what it is given
        ft = 'func() -> Void'
        ht = f'func({ft}) -> Void'
        top(g, f'func vrhold(f: {ft}) {{\n' + '\n'.join(b.lines) + '\n}')
        given = {'named': 'vrwork', 'lambda': 'func() {\n    vrwork()\n}', 'param': 'f',
                 'stored': 'vrh.f'}[gk]
        pre = Body()
        if gk == 'stored':
            top(g, hook)
            pre.line('val vrh = VRHook(vrwork)')
        more = f', f: {ft}' if gk == 'param' else ''
        arg = ', vrwork' if gk == 'param' else ''
        b = Body()
        if hr == 'stage_holder':
            b.line(f'val vrgs: [{ft}] = [vrwork]')
            b.line('vrgs.forEach(vrhold)')
        elif hr in ('param', 'chain', 'param_stored', 'giver_stored', 'stage'):
            pre.line(f'r({given})')
            top(g, f'func vrgo(r: {ht}{more}) {{\n' + '\n'.join(pre.lines) + '\n}')
            if hr == 'param':
                b.line(f'vrgo(vrhold{arg})')
            elif hr == 'chain':
                top(g, f'func vrmid(q: {ht}{more}) {{\n    vrgo(q{", f" if more else ""})\n}}')
                b.line(f'vrmid(vrhold{arg})')
            elif hr == 'param_stored':
                top(g, f'object VRKeep {{\n    var h: {ht}\n    init(h: {ht}) {{\n'
                       '        self.h = h\n    }\n}')
                b.line('val vrk = VRKeep(vrhold)')
                b.line('vrgo(vrk.h)')
            elif hr == 'stage':
                b.line(f'val vrks: [{ht}] = [vrhold]')
                b.line('vrks.forEach(vrgo)')
            else:
                top(g, f'object VRKeep2 {{\n    var h: func({ht}) -> Void\n'
                       f'    init(h: func({ht}) -> Void) {{\n        self.h = h\n    }}\n}}')
                b.line('val vrk2 = VRKeep2(vrgo)')
                b.line('vrk2.h(vrhold)')
        else:
            if hr == 'field':
                top(g, f'object VRKeep {{\n    var h: {ht}\n    init(h: {ht}) {{\n'
                       '        self.h = h\n    }\n}')
                pre.line('val vrk = VRKeep(vrhold)')
                pre.line(f'vrk.h({given})')
            elif hr == 'elem':
                pre.line(f'val vrks: [{ht}] = [vrhold]')
                pre.line(f'vrks[0]({given})')
            elif hr == 'var':
                pre.line(f'var vrkv: {ht} = vrhold')
                pre.line(f'vrkv({given})')
            else:
                top(g, f'func vrpick() -> {ht} {{\n    return vrhold\n}}')
                pre.line(f'vrpick()({given})')
            if gk == 'param':
                top(g, f'func vrouter(f: {ft}) {{\n' + '\n'.join(pre.lines) + '\n}')
                b.line('vrouter(vrwork)')
            else:
                b.lines.extend(pre.lines)
    b.line('println("done")')
    g.safe = near is not None
    if route == 'given':
        # Exact where the function behind the value is named by a caller:
        # every near miss is accepted. A function value read out of storage
        # is taken to hold a view of what a function reaches by itself, and
        # to give what it is given any function: rejected whenever what is
        # given changes a global (the twin, a change in place), or is not
        # known itself, or holds a view while it runs a function. Adding to
        # a bounded vector in place is no change that ends a view.
        if hr in ('param', 'chain'):
            g.safe = near == 'before' if gk == 'stored' else near is not None
        elif hr in ('giver_stored', 'stage_holder'):
            g.safe = near == 'before'
        else:
            g.safe = gk != 'stored' and (near == 'idle' or
                                         (near == 'inplace' and src == 'bounded'))
    # A function value read out of storage may change anything it can
    # reach: the twin and a change in place are rejected with it, and a
    # view that is given to one or beside a function is taken to be read
    # after the change. Those programs run clean.
    coarse = (route in ('fnfield', 'fnelem', 'fnvar', 'fn_callee', 'fn_named', 'field_view')
              and near in ('other', 'inplace')) or \
             (route in ('given_fn', 'field_view') and near == 'before') or \
             (route == 'given' and near is not None and not g.safe)
    if coarse:
        g.safe = False
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    # `clear()` leaves the slots of a list and of a bounded vector zeroed,
    # and so does `pop()` the slot it hands out (`drain`, IRON_SLOT_LEFT,
    # #2772): the view reads an element that is no longer in the list,
    # which is an empty string and no freed memory. Rejected all the same.
    g.stale_only = (src in ('list', 'bounded') and change in ('clear', 'drain') and not g.safe) or coarse
    # A `for` over a view of a growable list made in the loop header is the
    # loop over the list (#2367): every build counts the changes of the list
    # and stops the loop at the next round ("list changed while"), so the
    # break is rejected (E0377) and its run stops before it reads freed
    # memory. The other sources have no such count and are read freed.
    g.loop_stops = vk == 'loop' and src in ('list', 'nums', 'field', 'inner') and not g.safe \
        and not coarse
    return b


def area_builder(g):
    """A StringBuilder that is changed while something still has the buffer
    it then leaves (#2344). A builder is three numbers, the first the
    address of its buffer: every method that adds to it may move the
    buffer, `finish()` gives it to a String, and a builder that is given
    another value gives it back.

    `shape` is what is left with the old buffer: the variable of a `for`
    loop over what the builder is stored in (`loop`: the variable is the
    bytes of the element), or a view of the builder (`view`).

    With `loop`, `place` is what the loop is over: a global `list` of
    objects that hold a builder, an array of fixed size (`fixed`), a
    bounded vector (`bounded`), a list of objects that hold such an object
    (`nested`), a list of builders (`builders`). With `view` it is where
    the builder is: a `global`, a `field` of a global object, an `element`
    of a global list; `vk` is the view: its `bytes`, its `spare` room, its
    bytes given to a function that makes the call and reads them (`param`).

    `change`: text is added (`grow`), bytes (`bytes`), numbers (`ints`),
    room is reserved (`reserve`) or made (`spare`), the builder is finished
    (`finish`), emptied (`clear`: rejected, and nothing is freed,
    `g.stale_only`), given another value (`assign`), the element it is in
    is (`elem`), the list loses the element (`outer_clear`, a view only).
    `via` is who does it: the body of the loop (`stmt`, an error on every
    build), a `callee`, a chain of two (`callee2`), a `method`, a function
    given the builder for a `var` parameter (`var_param`), a `closure` a
    function runs, the function `given` by name, and under a loop a method
    called through an interface (`iface`) and a function value read out of
    a list (`fnvalue`), which the rule for the loop variable reads.

    `lent`: the loop, or the view, is in a function that is given the list
    or the builder by value. A value that holds a builder is never copied,
    so the function has the caller's, and the change reaches it under the
    global's name: the call that lends it is the one rejected.

    `g.expect` as in area_elemwrite: `always`, `checker` (accepted by a
    default build, E0377 with the checker, and at run time a read of freed
    memory under a view and a stop at the pin of the builder under a loop,
    `g.builder_stops`, #2539), `safe` for a near miss: the builder of the twin is changed
    (`other`), the loop is over indices and reads the element where it is
    (`index`), the builder lies behind a list stored in the element
    (`behind`), the view is read before the call only (`before`) or taken
    again after it (`retake`), the list the builder's element is in grows
    (`outer_grow`: the builder moves, its buffer does not)."""
    g.family = 'elemwrite'
    shape = g.pick('loop', 'loop', 'view')
    near = g.pick(None, None, None, None, None, 'other', 'near', 'near')
    top(g, 'object BRow {\n    var sb: StringBuilder\n    var n: Int\n    init(n: Int) {\n'
           '        self.sb = StringBuilder.with_capacity(8)\n        self.sb.push_str("ab")\n'
           '        self.n = n\n    }\n}')
    top(g, 'func brun(f: func() -> Void) {\n    f()\n}')
    setup = []
    via_setup = []
    ptype = None
    grows = {'grow': 'for k in range(400) {\n    {B}.push_str("more text for the builder")\n}',
             'bytes': 'for k in range(4000) {\n    {B}.push_byte(65)\n}',
             'ints': 'for k in range(2000) {\n    {B}.push_int(k)\n}',
             'reserve': '{B}.reserve(4000)',
             'spare': 'val room = {B}.spare(4000)\nprintln("{room.len()}")'}
    changes = dict(grows)
    changes['finish'] = ('{B}.push_str(" and text enough to be kept on the heap")\n'
                         'val made = {B}.finish()\nprintln("{made.len()}")')
    changes['clear'] = '{B}.clear()'
    changes['assign'] = '{B} = StringBuilder.with_capacity(4)'
    if shape == 'loop':
        place = g.pick('list', 'list', 'fixed', 'bounded', 'nested', 'builders')
        via = g.pick('stmt', 'callee', 'callee', 'callee2', 'method', 'var_param', 'closure',
                     'given', 'iface', 'fnvalue')
        if near == 'near':
            near = g.pick('index', 'behind')
        if near == 'behind':
            place = 'behind'
        if near and via == 'fnvalue':
            # a function value read out of storage may change anything a
            # reference reaches: the rule for the loop variable rejects the
            # near misses too, as for every other element (area_elemroute)
            via = 'callee'
        vk = 'for'
        if place == 'list':
            decl, builder, part = 'var {R}: [BRow] = [BRow(1), BRow(2)]', '{R}[0].sb', '.sb'
            changes['elem'] = '{R}[0] = BRow(7)'
            ptype = '[BRow]'
        elif place == 'fixed':
            decl, builder, part = 'var {R}: [BRow; 2] = [BRow(1), BRow(2)]', '{R}[0].sb', '.sb'
            changes['elem'] = '{R}[0] = BRow(7)'
            ptype = '[BRow; 2]'
        elif place == 'bounded':
            decl, builder, part = 'var {R}: [BRow; <=4] = [BRow(1), BRow(2)]', '{R}[0].sb', '.sb'
            changes['elem'] = '{R}[0] = BRow(7)'
        elif place == 'nested':
            top(g, 'object BOut {\n    var inner: BRow\n    init(n: Int) {\n'
                   '        self.inner = BRow(n)\n    }\n}')
            decl, builder, part = ('var {R}: [BOut] = [BOut(1), BOut(2)]', '{R}[0].inner.sb',
                                   '.inner.sb')
            changes['elem'] = '{R}[0] = BOut(7)'
            ptype = '[BOut]'
        elif place == 'behind':
            top(g, 'object BDeep {\n    var items: [BRow]\n    init(n: Int) {\n'
                   '        self.items = [BRow(n)]\n    }\n}')
            decl, builder, part = ('var {R}: [BDeep] = [BDeep(1), BDeep(2)]', '{R}[0].items[0].sb',
                                   '.items[0].sb')
        else:
            decl, builder, part = 'var {R}: [StringBuilder] = []', '{R}[0]', ''
            ptype = '[StringBuilder]'
            for r in ('bsrc', 'btwin'):
                setup += [f'{r}.push(StringBuilder.with_capacity(8))',
                          f'{r}.push(StringBuilder.with_capacity(8))',
                          f'{r}[0].push_str("ab")', f'{r}[1].push_str("ab")']
    else:
        place = g.pick('global', 'global', 'field', 'element')
        via = g.pick('callee', 'callee', 'callee2', 'method', 'closure', 'given')
        vk = g.pick('bytes', 'bytes', 'spare', 'param')
        if near == 'near':
            near = g.pick('before', 'retake', 'outer_grow')
        if near == 'outer_grow':
            place = 'element'
        if near in ('before', 'retake') and vk == 'param':
            vk = 'bytes'
        if vk == 'param' and via == 'method':
            # the reader makes the call: it has no object of the scenario
            via = 'callee'
        if place == 'global':
            decl, builder = 'var {R}: StringBuilder = StringBuilder.with_capacity(8)', '{R}'
            setup += ['bsrc.push_str("ab")', 'btwin.push_str("ab")']
        elif place == 'field':
            decl, builder = 'var {R}: BRow = BRow(1)', '{R}.sb'
            changes['elem'] = '{R} = BRow(7)'
        else:
            decl, builder = 'var {R}: [BRow] = [BRow(1), BRow(2)]', '{R}[0].sb'
            changes['elem'] = '{R}[0] = BRow(7)'
            changes['outer_clear'] = '{R}.clear()'
    # a near miss goes on reading the builder: it is added to, not emptied
    if near == 'outer_grow':
        change, what = 'outer_grow', 'for k in range(200) {\n    {R}.push(BRow(k))\n}'
    else:
        names = sorted(grows) if near or via == 'var_param' else sorted(changes)
        if via == 'stmt' and near is None:
            # the String `finish()` made lives to the end of the round
            names = [c for c in names if c != 'finish']
        change = g.pick(*names)
        what = changes[change]
    root = 'btwin' if near == 'other' else 'bsrc'
    target = builder.replace('{R}', root)
    work = what.replace('{B}', target).replace('{R}', root)
    top(g, decl.replace('{R}', 'bsrc'))
    top(g, decl.replace('{R}', 'btwin'))
    top(g, 'func bwork() {\n    ' + ind(work) + '\n}')
    if via == 'callee':
        call = 'bwork()'
    elif via == 'callee2':
        top(g, 'func bwork2() {\n    bwork()\n}')
        call = 'bwork2()'
    elif via == 'method':
        top(g, 'object BDoer {\n    var n: Int\n    init(n: Int) {\n        self.n = n\n    }\n'
               '    func run() {\n        self.n += 1\n        bwork()\n    }\n}')
        via_setup.append('var bd = BDoer(0)')
        call = 'bd.run()'
    elif via == 'var_param':
        top(g, 'func bfill(var sb: StringBuilder) {\n    '
               + ind(what.replace('{B}', 'sb')) + '\n}')
        call = f'bfill({target})'
    elif via == 'closure':
        call = 'brun(func() {\n    bwork()\n})'
    elif via == 'given':
        call = 'brun(bwork)'
    elif via == 'iface':
        top(g, 'interface BStep {\n    func run()\n}')
        top(g, 'object BIdle impl BStep {\n    var k: Int\n    init() {\n        self.k = 0\n    }\n'
               '    func run() {\n        self.k += 1\n    }\n}')
        top(g, 'object BActs impl BStep {\n    var k: Int\n    init() {\n        self.k = 0\n    }\n'
               '    func run() {\n        self.k += 1\n        bwork()\n    }\n}')
        top(g, 'func bpick(n: Int) -> BStep {\n    if n > 0 {\n        return BActs()\n    }\n'
               '    return BIdle()\n}')
        via_setup.append('var bstep = bpick(1)')
        call = 'bstep.run()'
    elif via == 'fnvalue':
        top(g, 'var bhooks: [func() -> Void] = [bwork]')
        call = 'val bhook = bhooks[0]\nbhook()'
    else:
        call = work
    # lent: drawn last, so that it changes no other choice
    lent = g.pick(False, False, True)
    if shape == 'loop':
        # the body's own change, and a list of the element, are other rules
        lent = lent and ptype is not None and via != 'stmt' and near in (None, 'other')
    else:
        # a function that changes what it was lent, under another name,
        # is rejected whatever it has read (the operand rule does not know
        # the order): `before` and `retake` are no near misses there
        lent = lent and vk == 'bytes' and near in (None, 'other')
    g.tag('builder', shape, place, change, vk, via, near or 'breaks', 'lent' if lent else 'own')
    b = Body()
    for x in setup:
        b.line(x)
    if not lent:
        for x in via_setup:
            b.line(x)
    if lent:
        inner = Body()
        for x in via_setup:
            inner.line(x)
        if shape == 'loop':
            inner.open('for x in xs')
            inner.line(call)
            inner.line(f'val bb = x{part}.bytes()')
            inner.line('println("{bb[0]}")')
            inner.close()
            top(g, f'func blent(xs: {ptype}) {{\n' + '\n'.join(inner.lines) + '\n}')
            b.line('blent(bsrc)')
        else:
            inner.line('val vw = sb.bytes()')
            inner.line(call)
            inner.line('println("{vw[0]}")')
            top(g, 'func blent(sb: StringBuilder) {\n' + '\n'.join(inner.lines) + '\n}')
            b.line('blent(' + builder.replace('{R}', 'bsrc') + ')')
    elif shape == 'loop':
        if near == 'index':
            b.open('for i in range(2)')
            b.line(call)
            b.line(f'val bb = bsrc[i]{part}.bytes()')
        else:
            b.open('for x in bsrc')
            b.line(call)
            b.line(f'val bb = x{part}.bytes()')
        b.line('println("{bb[0]}")')
        b.close()
    else:
        take = builder.replace('{R}', 'bsrc') + ('.spare(4)' if vk == 'spare' else '.bytes()')
        read = 'vw[0] = 65\nprintln("{vw[0]}")' if vk == 'spare' else 'println("{vw[0]}")'
        if vk == 'param':
            top(g, 'func bread(vw: Bytes) {\n    ' + ind(call) + '\n    println("{vw[0]}")\n}')
            b.line(f'bread({take})')
        elif near == 'before':
            b.line(f'val vw = {take}')
            b.line(read)
            b.line(call)
        elif near == 'retake':
            b.line(f'var vw = {take}')
            b.line(read)
            b.line(call)
            b.line(f'vw = {take}')
            b.line(read)
        else:
            b.line(f'val vw = {take}')
            b.line(call)
            b.line(read)
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'always' if via == 'stmt' else 'checker'
    g.view_loop = False
    g.loop_stops = False
    # `clear()` keeps the buffer: what is read is stale, and not freed
    g.stale_only = change == 'clear' and not g.safe
    # A builder has a `drop` block. Under the round of a loop over a list
    # the element is guarded (#2382): a builder in it that is given another
    # value, and an element that is replaced, stop the program before the
    # buffer is given back. The break is rejected with the checker all the
    # same. A loop over an array of fixed size or a bounded vector guards
    # every element it has not finished reading in the same way (#2398).
    # A builder that is added to or finished releases nothing the guard
    # sees.
    g.guard_stops = (shape == 'loop' and
                     place in ('list', 'nested', 'builders', 'fixed', 'bounded') and
                     change in ('assign', 'elem') and via != 'stmt' and not g.safe)
    # An array that is also lent to a function is guarded for that call
    # where it lies (#2390): whichever guard is met first stops the program.
    # That may be the guard against a change of the builder (#2391): the
    # assignment stores before it releases what it replaces (#2805), and the
    # store asks that guard.
    g.guard_or_lent = g.guard_stops and lent and place in ('fixed', 'bounded')
    # The round pins the buffer of a builder its variable has (#2539): a
    # builder that is added to past its capacity, given room, finished or
    # released under the round stops the program before the variable reads
    # the buffer it left. The break is rejected with the checker all the
    # same.
    g.builder_stops = (shape == 'loop' and via != 'stmt' and not g.safe and
                       not g.stale_only and not g.guard_stops)
    return b


def area_viewlater(g):
    """A view of a list in an object behind a `shared` handle, held by a
    closure that outlives the function that wrote it, and read after the
    list was changed under another name that the caller of that function
    makes the same object (#2667).

    The closure captures a handle parameter of the function that writes
    it. `keep` is how it outlives the call: it is `returned`, kept in a
    `field` by an `init`, added to a global `list`, written in a closure
    that is returned in turn (`nested`), or returned by a function whose
    caller hands its own parameter on (`handed`). `roles` says under which
    names the view is held and the change made: the parameter and a global
    (`param_global`), the global and the parameter (`global_param`), or two
    parameters (`two_params`). `holder` is what holds the view while the
    change runs: a function that is given the handle (`func`), one that
    hands it on (`deep`), or the method itself (`method`). `by` is who
    makes the change: a closure written at the call (`lambda`) or, for a
    change behind the global, a function given by name (`named`). `what`
    is the change: the list is added to (`push`) or replaced (`assign`).

    Every break is accepted by a default build and reads the buffer the
    list left (the test runs under valgrind, PF_BORROW_MEMCHECK), and is
    E0377 with the checker, at the call that gives one object for both
    names. Near misses (`g.safe`), which are exact and accepted in every
    mode: the caller gives another object (`other_object`), the change is
    of another list of the object (`other_field`), an element is given
    another value where it sits (`in_place`), or nothing is changed
    (`reads`)."""
    g.family = 'elemwrite'
    keep = g.pick('returned', 'returned', 'field', 'list', 'nested', 'handed')
    roles = g.pick('param_global', 'param_global', 'global_param', 'two_params')
    holder = g.pick('func', 'func', 'deep', 'method')
    by = g.pick('lambda', 'named') if roles == 'param_global' else 'lambda'
    what = g.pick('push', 'push', 'assign')
    near = g.pick(None, None, None, None, None, 'other_object', 'other_field', 'in_place', 'reads')
    g.tag('viewlater', keep, roles, holder, by, what, near or 'breaks')

    g.tops.append('func vlname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    grow = {'push': 'for k in range(64) {\n            self.items.push(vlname(k))\n        }',
            'assign': 'self.items = [vlname(7)]'}[what]
    g.tops.append(
        'object VLBook {\n    var items: [String]\n    var notes: [String]\n'
        '    init() {\n        self.items = [vlname(30), vlname(31)]\n'
        '        self.notes = [vlname(40)]\n    }\n'
        '    func flush(f: func() -> Void) {\n        val v = self.items.view()\n        f()\n'
        '        println(v[0].upper())\n    }\n'
        f'    func more() {{\n        {grow}\n    }}\n'
        '    func note() {\n        for k in range(64) {\n            self.notes.push(vlname(k))\n'
        '        }\n    }\n'
        '    func set_first() {\n        self.items[0] = vlname(9)\n    }\n}')
    g.tops.append('func vlhold(b: shared VLBook, f: func() -> Void) {\n    b.flush(f)\n}')
    g.tops.append('func vldeep(b: shared VLBook, f: func() -> Void) {\n    vlhold(b, f)\n}')
    g.tops.append('val vlgb: shared VLBook = shared VLBook()')

    method = {'other_field': 'note', 'in_place': 'set_first'}.get(near, 'more')
    recv, target = {'param_global': ('x', 'vlgb'), 'global_param': ('vlgb', 'x'),
                    'two_params': ('x', 'y')}[roles]
    change = 'println("nothing")' if near == 'reads' else f'{target}.{method}()'
    if by == 'named':
        g.tops.append(f'func vlchg() {{\n    {change}\n}}')
        given = 'vlchg'
    else:
        given = f'func() {{\n    {change}\n}}'
    call = {'func': f'vlhold({recv}, {given})', 'deep': f'vldeep({recv}, {given})',
            'method': f'{recv}.flush({given})'}[holder]

    def inside(text, depth):
        return '\n'.join('    ' * depth + x for x in text.split('\n'))

    params = 'x: shared VLBook, y: shared VLBook' if roles == 'two_params' else 'x: shared VLBook'
    names = 'x, y' if roles == 'two_params' else 'x'
    b = Body()
    b.line('val vlb = shared VLBook()')
    b.line('val vlb2 = shared VLBook()')
    if roles == 'two_params':
        args = 'vlb, vlb2' if near == 'other_object' else g.pick('vlb, vlb', 'vlgb, vlgb')
    else:
        args = 'vlb' if near == 'other_object' else 'vlgb'
    if keep in ('returned', 'handed'):
        g.tops.append(f'func vlmk({params}) -> func() -> Void {{\n    return func() {{\n'
                      f'{inside(call, 2)}\n    }}\n}}')
        maker = 'vlmk'
        if keep == 'handed':
            g.tops.append(f'func vlmid({params}) -> func() -> Void {{\n'
                          f'    return vlmk({names})\n}}')
            maker = 'vlmid'
        b.line(f'val vlc = {maker}({args})')
        b.line('vlc()')
    elif keep == 'nested':
        g.tops.append(f'func vlmk({params}) -> func() -> func() -> Void {{\n'
                      '    return func() -> func() -> Void {\n        return func() {\n'
                      f'{inside(call, 3)}\n        }}\n    }}\n}}')
        b.line(f'val vlo = vlmk({args})')
        b.line('val vlc = vlo()')
        b.line('vlc()')
    elif keep == 'field':
        g.tops.append('object VLKeeper {\n    var f: func() -> Void\n'
                      f'    init({params}) {{\n        self.f = func() {{\n'
                      f'{inside(call, 3)}\n        }}\n    }}\n}}')
        b.line(f'val vlk = VLKeeper({args})')
        b.line('vlk.f()')
    else:
        g.tops.append('var vljobs: [func() -> Void] = []')
        g.tops.append(f'func vladd({params}) {{\n    vljobs.push(func() {{\n'
                      f'{inside(call, 2)}\n    }})\n}}')
        b.line(f'vladd({args})')
        b.line('val vlj = vljobs[0]')
        b.line('vlj()')
    b.line('println("{vlgb.items.len()} {vlgb.notes.len()} {vlb.items.len()} {vlb2.items.len()}")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = False
    return b


def area_viewgiven(g):
    """A view of a list in an object behind a `shared` handle, held by a
    closure that its function gives to a function value, which runs it
    during the call: the view is read after the list was changed under
    another name that the caller of the function makes the same object
    (#2698). The closure is code that runs at a time the walk of its
    function does not follow, as the closures of `viewlater` are.

    `give` is how the closure reaches what runs it: bound to a `val` and
    given to a function parameter (`bound`), written where it is given
    (`at_call`), given by a second closure that is given too (`twice`),
    given to a method called through an interface (`iface`), given to a
    function value read out of a global into a `val` (`stored`), or run by
    a later entry of the function, which the function it was given enters
    again (`reentered`, a parameter and a global only). `runner` is what the
    caller gives for the function parameter: a function that calls what it
    is given (`run`), one that hands it on (`relay`) or a lambda. `roles`,
    `what` and the near misses are those of `viewlater`. `holder` is what
    holds the view while the change runs: a method that is given the other
    handle and makes the change itself (`both`), a function or a method that is given a closure which
    makes the change (`func`, `method`), or the same with that closure bound
    to a `val` of the function (`captured`).

    Every break is accepted by a default build and reads the buffer the
    list left (PF_BORROW_MEMCHECK), and is E0377 with the checker, at the
    call that gives one object for both names. The near misses (`g.safe`)
    are exact and accepted in every mode, except with `stored`: a closure
    that changes a list behind a handle, given to a function value read out
    of storage, is rejected by the rule of #2570 (the function behind the
    value may hold a view of that list), and those programs run clean."""
    g.family = 'elemwrite'
    give = g.pick('bound', 'bound', 'at_call', 'at_call', 'twice', 'iface', 'stored', 'reentered')
    runner = g.pick('run', 'run', 'relay', 'lambda')
    roles = g.pick('param_global', 'param_global', 'global_param', 'two_params', 'two_params')
    holder = g.pick('both', 'both', 'func', 'method', 'captured')
    what = g.pick('push', 'push', 'assign')
    near = g.pick(None, None, None, None, None, 'other_object', 'other_field', 'in_place', 'reads')
    if give == 'reentered':
        roles = 'param_global'
    g.tag('viewgiven', give, runner if give in ('bound', 'at_call', 'twice') else '-', roles,
          holder, what, near or 'breaks')

    g.tops.append('func vgname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    grow = {'push': 'for k in range(64) {\n            self.items.push(vgname(k))\n        }',
            'assign': 'self.items = [vgname(7)]'}[what]
    g.tops.append(
        'object VGBook {\n    var items: [String]\n    var notes: [String]\n'
        '    init() {\n        self.items = [vgname(30), vgname(31)]\n'
        '        self.notes = [vgname(40)]\n    }\n'
        '    func flush(f: func() -> Void) {\n        val v = self.items.view()\n        f()\n'
        '        println(v[0].upper())\n    }\n'
        f'    func more() {{\n        {grow}\n    }}\n'
        '    func note() {\n        for k in range(64) {\n            self.notes.push(vgname(k))\n'
        '        }\n    }\n'
        '    func set_first() {\n        self.items[0] = vgname(9)\n    }\n'
        '    func count() -> Int {\n        return self.items.len()\n    }\n'
        '    func both_more(o: shared VGBook) {\n        val v = self.items.view()\n'
        '        o.more()\n        println(v[0].upper())\n    }\n'
        '    func both_note(o: shared VGBook) {\n        val v = self.items.view()\n'
        '        o.note()\n        println(v[0].upper())\n    }\n'
        '    func both_set_first(o: shared VGBook) {\n        val v = self.items.view()\n'
        '        o.set_first()\n        println(v[0].upper())\n    }\n'
        '    func both_reads(o: shared VGBook) {\n        val v = self.items.view()\n'
        '        println("{o.count()}")\n        println(v[0].upper())\n    }\n}')
    g.tops.append('func vghold(b: shared VGBook, f: func() -> Void) {\n    b.flush(f)\n}')
    g.tops.append('func vgrun(c: func() -> Void) {\n    c()\n}')
    g.tops.append('func vgrelay(c: func() -> Void) {\n    vgrun(c)\n}')
    g.tops.append('val vggb: shared VGBook = shared VGBook()')
    g.tops.append('val vgga: shared VGBook = shared VGBook()')

    method = {'other_field': 'note', 'in_place': 'set_first'}.get(near, 'more')
    recv, target = {'param_global': ('x', 'vggb'), 'global_param': ('vggb', 'x'),
                    'two_params': ('x', 'y')}[roles]
    change = 'println("nothing")' if near == 'reads' else f'{target}.{method}()'
    pre = ''
    if holder == 'both':
        call = f'{recv}.both_{"reads" if near == "reads" else method}({target})'
    else:
        given = f'func() {{\n    {change}\n}}'
        if holder == 'captured':
            pre = f'    val vgchg = func() {{\n        {change}\n    }}\n'
            given = 'vgchg'
        call = (f'vghold({recv}, {given})' if holder in ('func', 'captured') and g.pick(0, 1)
                else f'{recv}.flush({given})')

    def inside(text, depth):
        return '\n'.join('    ' * depth + x for x in text.split('\n'))

    handles = 'x: shared VGBook, y: shared VGBook' if roles == 'two_params' else 'x: shared VGBook'
    qtype = 'func(func() -> Void) -> Void'
    closure = f'func() {{\n{inside(call, 2)}\n    }}'
    b = Body()
    b.line('val vgb = shared VGBook()')
    b.line('val vgb2 = shared VGBook()')
    if roles == 'two_params':
        args = 'vgb, vgb2' if near == 'other_object' else g.pick('vgb, vgb', 'vggb, vggb')
    else:
        args = 'vgb' if near == 'other_object' else 'vggb'
    given_runner = {'run': 'vgrun', 'relay': 'vgrelay',
                    'lambda': 'func(c: func() -> Void) {\n        c()\n    }'}[runner]
    if give in ('bound', 'at_call', 'twice', 'reentered'):
        if give == 'bound':
            body = f'{pre}    val vgc = {closure}\n    q(vgc)\n'
        elif give == 'twice':
            body = (f'{pre}    val vgc = {closure}\n    val vgd = func() {{\n        q(vgc)\n    }}\n'
                    '    q(vgd)\n')
        else:
            body = f'{pre}    q({closure})\n'
        g.tops.append(f'func vgmk(q: {qtype}, {handles}) {{\n{body}}}')
        if give == 'reentered':
            # the first entry is given what the caller would give; the
            # second, entered by the function the first was given, another
            # object, and it is given a function that runs the closure of
            # the first
            b.line('vgmk(func(c1: func() -> Void) {\n'
                   '        vgmk(func(c2: func() -> Void) {\n            c1()\n        }, vgga)\n'
                   f'    }}, {args})')
        else:
            b.line(f'vgmk({given_runner}, {args})')
    elif give == 'iface':
        g.tops.append('interface VGRunner {\n    readonly func go(c: func() -> Void)\n}')
        g.tops.append('object VGNow impl VGRunner {\n    var n: Int\n    init() {\n        self.n = 0\n    }\n'
                      '    readonly func go(c: func() -> Void) {\n        c()\n    }\n}')
        g.tops.append(f'func vgmk(r: VGRunner, {handles}) {{\n{pre}    r.go({closure})\n}}')
        b.line(f'vgmk(VGNow(), {args})')
    else:
        g.tops.append(f'val vgq: {qtype} = vgrun')
        g.tops.append(f'func vgmk({handles}) {{\n{pre}    val q = vgq\n    q({closure})\n}}')
        b.line(f'vgmk({args})')
    b.line('println("{vggb.items.len()} {vggb.notes.len()} {vgb.items.len()} {vgb2.items.len()}")')
    g.safe = near is not None
    coarse = give == 'stored' and near not in (None, 'reads')
    if coarse:
        g.safe = False
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = coarse
    return b


def area_viewroute(g):
    """`viewread` by the routes the rule of #2228 did not follow (#2376):
    see area_viewread."""
    return area_viewread(g, routes=True)


def area_viewfn(g):
    """A view that is reached or changed through a lambda, the result of a
    function value, a list stage or a `var` view parameter (#2696): the
    shapes of its members #2658, #2682, #2681, #2695, #2651 and #2690 that
    the checker alone rejects.

    `src` is what the view is of: a global list (`list`) or the bytes of a
    global String (`text`). `route`:
      - `inplace`: the change is made in a lambda that is called where it
        is written, in the function that holds the view (`main`), in a
        function it calls (`callee`), inside a lambda given to a function
        that holds the view (`given`), or by a callee that runs its
        parameter in such a lambda (`via`); or the lambda is given the
        view for its parameter and changes the source before it reads the
        parameter, called where it is written (`viewarg`) or by the name
        of the `val` it is bound to (`boundarg`);
      - `lresult`: the view is the result of a lambda that is given the
        list or the String, bound to a `val` (`bound`) or written at the
        call (`atcall`);
      - `optional`: the view is the result of a function with a `String?`
        parameter beside its view parameter (`plain`), or of such a method
        called through an interface (`iface`);
      - `part`: the view is the result of a function that returns a view of
        a part of the list it is given (a list in an element, the bytes of
        an element), held where it is called (`main`) or by a function
        that was given the list (`callee`);
      - `reduce`: the view is the start value of `reduce`, beside a
        function by name (`named`), a lambda (`lambda`) or a function the
        caller was given (`param`), which changes the source before it
        reads the view, or the view `reduce` returns is read after the
        change (`result`);
      - `varparam`: the view reaches a variable through a `var` view
        parameter, from a view (`view`) or from the list or the String
        itself (`source`) the call is given; the callee is a method called
        through an interface (`iface`) or through a `shared` handle
        (`handle`); or the variable is then handed to a function that
        changes the source before it reads its view parameter (`handed`).

    Every break is accepted by a default build and reads freed memory
    (PF_BORROW_MEMCHECK), and is E0377 with the checker. Near misses
    (`g.safe`), accepted in every mode and clean: the twin of the source is
    changed (`other`), the view is read before the change only
    (`before`), or (for `varparam`) the callee leaves a slice of the
    variable in it and only reads what it is given beside it, which is
    then changed (`beside`)."""
    g.family = 'elemwrite'
    src = g.pick('list', 'list', 'text')
    route = g.pick('inplace', 'inplace', 'lresult', 'optional', 'part', 'reduce', 'reduce',
                   'varparam', 'varparam')
    form = {'inplace': ('main', 'callee', 'given', 'via', 'viewarg', 'boundarg'),
            'lresult': ('bound', 'atcall'),
            'optional': ('plain', 'iface'), 'part': ('main', 'callee'),
            'reduce': ('named', 'lambda', 'param', 'result'),
            'varparam': ('view', 'source', 'iface', 'handle', 'handed')}[route]
    form = g.pick(*form)
    near = g.pick(None, None, None, 'other', 'before', 'beside')
    if near == 'beside' and route != 'varparam':
        near = 'other'
    if near == 'before' and route == 'inplace' and form in ('viewarg', 'boundarg'):
        near = 'other'
    if near == 'before' and form == 'handed':
        near = 'other'
    if near == 'beside' and form == 'iface':
        # (what an implementor leaves in the variable is not read: the
        # signature decides, and the call is rejected)
        form = 'handle'
    beside = near == 'beside'
    if near == 'before' and (route == 'reduce' or form in ('given', 'callee') and route != 'inplace'):
        near = 'other'
    if near == 'before' and route == 'inplace' and form == 'given':
        near = 'other'
    g.tag('viewfn', src, route, form, near or 'breaks')

    g.tops.append('func vfname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    part = route == 'part'
    if src == 'list':
        vt = 'View[String]'
        if part:
            g.tops.append('var vfrows: [[String]] = [[vfname(1), vfname(2)], [vfname(3)]]')
            g.tops.append('var vfrows2: [[String]] = [[vfname(4)], [vfname(5)]]')
            target = 'vfrows2[0]' if near == 'other' else 'vfrows[0]'
            g.tops.append('func vfpart(r: [[String]]) -> View[String] {\n    return r[0].view()\n}')
            source, take = 'vfrows', 'vfpart(vfrows)'
        else:
            g.tops.append('var vfxs: [String] = [vfname(1), vfname(2)]')
            g.tops.append('var vfys: [String] = [vfname(3), vfname(4)]')
            target = 'vfys' if near == 'other' else 'vfxs'
            source, take = 'vfxs', 'vfxs.view()'
        g.tops.append(f'func vfchg() {{\n    for k in range(64) {{\n        {target}.push(vfname(k))\n'
                      '    }\n}')
        local, local_take = 'val vfloc = [vfname(8), vfname(9)]', 'vfloc.view()'

        def read(v):
            return f'println({v}[0].upper())'
    else:
        vt = 'Bytes'
        if part:
            g.tops.append('var vfxs: [String] = [vfname(1), vfname(2)]')
            g.tops.append('var vfys: [String] = [vfname(3), vfname(4)]')
            target = 'vfys[0]' if near == 'other' else 'vfxs[0]'
            g.tops.append('func vfpart(l: [String]) -> Bytes {\n    return l[0].bytes()\n}')
            source, take = 'vfxs', 'vfpart(vfxs)'
        else:
            g.tops.append('var vfs = vfname(5)')
            g.tops.append('var vft = vfname(6)')
            target = 'vft' if near == 'other' else 'vfs'
            source, take = 'vfs', 'vfs.bytes()'
        g.tops.append(f'func vfchg() {{\n    {target} = vfname(7)\n}}')
        local, local_take = 'val vfloc = vfname(8)', 'vfloc.bytes()'

        def read(v):
            return f'println("{{{v}[0]}}")'
    st = 'String' if src == 'text' else '[String]'
    made = 'p.bytes()' if src == 'text' else 'p.view()'

    b = Body()

    def held(lines_before, change, v='v'):
        """The view is live across `change`, or read before it only."""
        for x in lines_before:
            b.line(x)
        if near == 'before':
            b.line(read(v))
            b.line(change)
        else:
            b.line(change)
            b.line(read(v))

    if route == 'inplace':
        if form == 'main':
            held([f'val v = {take}'], 'func() {\n    vfchg()\n}()')
        elif form == 'callee':
            g.tops.append('func vfch() {\n    func() {\n        vfchg()\n    }()\n}')
            held([f'val v = {take}'], 'vfch()')
        elif form == 'via':
            g.tops.append('func vfvia(f: func() -> Void) {\n    func() {\n        f()\n    }()\n}')
            held([f'val v = {take}'], 'vfvia(vfchg)')
        elif form == 'viewarg':
            b.line(f'func(w: {vt}) {{\n    vfchg()\n    {read("w")}\n}}({take})')
        elif form == 'boundarg':
            b.line(f'val vfg = func(w: {vt}) {{\n    vfchg()\n    {read("w")}\n}}')
            b.line(f'vfg({take})')
        else:
            g.tops.append(f'func vfapply(f: func() -> Void) {{\n    val v = {take}\n    f()\n'
                          f'    {read("v")}\n}}')
            b.line('vfapply(func() {\n    func() {\n        vfchg()\n    }()\n})')
    elif route == 'lresult':
        lam = f'func(p: {st}) -> {vt} {{\n    return {made}\n}}'
        if form == 'bound':
            held([f'val vff = {lam}', f'val v = vff({source})'], 'vfchg()')
        else:
            held([f'val v = {lam}({source})'], 'vfchg()')
    elif route == 'optional' and form == 'iface':
        g.tops.append(f'interface VfPick {{\n    func pick(a: String?, b: {vt}) -> {vt}\n}}')
        g.tops.append('object VfFirst impl VfPick {\n    var n: Int\n    init() {\n        self.n = 0\n    }\n'
                      f'    func pick(a: String?, b: {vt}) -> {vt} {{\n        return b\n    }}\n}}')
        held(['var vfp: VfPick = VfFirst()', 'val vfo = vfname(3)', f'val v = vfp.pick(vfo, {take})'],
             'vfchg()')
    elif route == 'optional':
        g.tops.append(f'func vfpick(a: String?, b: {vt}) -> {vt} {{\n    return b\n}}')
        held(['val vfo = vfname(3)', f'val v = vfpick(vfo, {take})'], 'vfchg()')
    elif route == 'part':
        if form == 'main':
            held([f'val v = {take}'], 'vfchg()')
        else:
            pt = '[String]' if src == 'text' else '[[String]]'
            g.tops.append(f'func vfhold(r: {pt}) {{\n    val v = vfpart(r)\n    vfchg()\n'
                          f'    {read("v")}\n}}')
            b.line(f'vfhold({source})')
    elif route == 'reduce':
        b.line('val vfints: [Int] = [1]')
        step = f'vfchg()\n    {read("v")}\n    return v'
        if form == 'result':
            g.tops.append(f'func vfstep(v: {vt}, i: Int) -> {vt} {{\n    return v\n}}')
            b.line(f'val r = vfints.reduce({take}, vfstep)')
            b.line('vfchg()')
            b.line(read('r'))
        elif form == 'lambda':
            b.line(f'val r = vfints.reduce({take}, func(v: {vt}, i: Int) -> {vt} {{\n    {step}\n}})')
            b.line('println("{r.len()}")')
        else:
            g.tops.append(f'func vfstep(v: {vt}, i: Int) -> {vt} {{\n    {step}\n}}')
            if form == 'named':
                b.line(f'val r = vfints.reduce({take}, vfstep)')
                b.line('println("{r.len()}")')
            else:
                g.tops.append(f'func vfrun(f: func({vt}, Int) -> {vt}) {{\n'
                              '    val ints: [Int] = [1]\n'
                              f'    val r = ints.reduce({take}, f)\n'
                              '    println("{r.len()}")\n}')
                b.line('vfrun(vfstep)')
    else:
        # `beside`: the callee keeps a slice of the variable and reads the
        # other argument only.
        if form == 'source':
            assign = 'dst = dst.slice(0, 1)\n    println("{p.len()}")' if beside else f'dst = {made}'
            sig, given = f'var dst: {vt}, p: {st}', source
        else:
            assign = 'dst = dst.slice(0, 1)\n    println("{src.len()}")' if beside else 'dst = src'
            sig, given = f'var dst: {vt}, src: {vt}', take
        before = [local, f'var r = {local_take}']
        if form == 'iface':
            g.tops.append(f'interface VfSet {{\n    func set({sig}) -> Void\n}}')
            g.tops.append('object VfSetter impl VfSet {\n    var n: Int\n    init() {\n        self.n = 0\n    }\n'
                          f'    func set({sig}) -> Void {{\n    {assign}\n    }}\n}}')
            before += ['var vfk: VfSet = VfSetter()', f'vfk.set(r, {given})']
        elif form == 'handle':
            g.tops.append('object VfKeeper {\n    var n: Int\n    init() {\n        self.n = 0\n    }\n'
                          f'    func set({sig}) {{\n    {assign}\n    }}\n}}')
            before += ['val vfk = shared VfKeeper()', f'vfk.set(r, {given})']
        else:
            g.tops.append(f'func vfset({sig}) {{\n    {assign}\n}}')
            before.append(f'vfset(r, {given})')
        if form == 'handed':
            g.tops.append(f'func vfshow(w: {vt}) {{\n    vfchg()\n    {read("w")}\n}}')
            for x in before:
                b.line(x)
            b.line('vfshow(r)')
        else:
            held(before, 'vfchg()', v='r')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = False
    return b


def area_viewhandle(g):
    """A view of a list in an object behind a `shared` handle, read after
    the list was changed behind a handle that has no name (#2646).

    One `VHBook` is behind the global `vhb`, in the field `vhlib.b`, in the
    element `vhs[0]` and is what `vhpick()` returns. `view` is the handle
    the view is held behind and `chg` the one the change is made through:
    the name (`name`), the field of the global (`gfield`), the element
    (`gelem`), the result of the call (`result`), and in `main` the field
    of a local (`lfield`), a `val` bound to the field (`bound`) and a `var`
    that was given it (`varh`). `route` is how the change comes to run
    while a method of the book holds a view of its `items`: a lambda written
    at the call that calls a method (`lambda`) or changes the list itself
    (`direct`), a function given by name (`named`), the same handed on by a
    function that was given it (`hand`), a function the method calls by
    name, with no function value at all (`byname`), a function that takes
    the handle and is given it by the holder (`takes`), the method's own
    handle parameter (`param`), and a function that is given the view as an
    argument beside a lambda (`viewarg`). `far_form` is how a function that
    changes by name reaches the book: a handle it writes (`plain`), the
    variable of a loop over the list of handles (`loopvar`), the binding of
    a pattern of an enum value (`arm`). `what` is the change: the list is added
    to (`push`) or replaced (`assign`).

    Every break is accepted by a default build and reads the buffer the
    list left (the test runs under valgrind, PF_BORROW_MEMCHECK), and is
    E0377 with the checker. Near misses (`g.safe`), which are exact and are
    accepted in every mode: the change is of another list of the object
    (`other_field`), of an object of another type (`other_type`), an
    element given another value where it sits (`in_place`); the receiver is
    no `shared` object (`inline`), a handle `main` made and never gave away
    (`private`), or one of two handles each bound to an object made for it
    (`two_fresh`)."""
    g.family = 'elemwrite'
    route = g.pick('lambda', 'lambda', 'direct', 'named', 'named', 'hand', 'byname', 'takes',
                   'param', 'viewarg')
    what = g.pick('push', 'push', 'assign')
    far_form = g.pick('plain', 'plain', 'loopvar', 'arm')
    near = g.pick(None, None, None, None, 'other_field', 'other_type', 'in_place', 'inline',
                  'private', 'two_fresh')
    everywhere = ('name', 'gfield', 'gelem', 'result')
    in_main = everywhere + ('lfield', 'bound', 'varh')
    # where each side is written: in `main`, or in a function of its own
    view_in_main = route not in ('hand', 'takes')
    chg_in_main = route in ('lambda', 'direct', 'param', 'viewarg')
    view = g.pick(*(in_main if view_in_main else everywhere))
    chg = g.pick(*(in_main if chg_in_main else everywhere))
    if view == 'name' and chg == 'name':
        chg = 'gfield'
    if near in ('inline', 'private') and route in ('hand', 'takes', 'param'):
        route = 'lambda'
        chg = g.pick(*in_main)
    if near == 'two_fresh' and route not in ('lambda', 'direct', 'param', 'viewarg'):
        route = 'lambda'
    if (near == 'in_place' and route in ('direct', 'takes')) or \
            (near == 'other_field' and route == 'takes'):
        # (a handle read out of a field and given to a function value that
        # changes behind it is the operand rule's, whatever is changed)
        route = 'lambda'
    if route == 'direct' and chg == 'varh' and what == 'assign':
        # a field assigned through a captured `var` handle does not build
        # (#2589)
        what = 'push'
    if route not in ('named', 'hand', 'byname') or near == 'other_type':
        far_form = 'plain'
    g.tag('viewhandle', route, what, view, chg, far_form, near or 'breaks')

    g.tops.append('func vhname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    grow = {'push': 'for k in range(64) {\n            self.items.push(vhname(k))\n        }',
            'assign': 'self.items = [vhname(7)]'}[what]
    g.tops.append(
        'object VHBook {\n    var items: [String]\n    var notes: [String]\n'
        '    init() {\n        self.items = [vhname(30), vhname(31)]\n'
        '        self.notes = [vhname(40)]\n    }\n'
        '    func flush(f: func() -> Void) {\n        val v = self.items.view()\n        f()\n'
        '        println(v[0].upper())\n    }\n'
        '    func flushn() {\n        val v = self.items.view()\n        vhchg()\n'
        '        println(v[0].upper())\n    }\n'
        '    func flushb(o: shared VHBook) {\n        val v = self.items.view()\n'
        '        o.more()\n        println(v[0].upper())\n    }\n'
        f'    func more() {{\n        {grow}\n    }}\n'
        '    func note() {\n        for k in range(64) {\n            self.notes.push(vhname(k))\n'
        '        }\n    }\n'
        '    func set_first() {\n        self.items[0] = vhname(9)\n    }\n}')
    g.tops.append('object VHShelf {\n    var items: [String]\n'
                  '    init() {\n        self.items = [vhname(50)]\n    }\n'
                  '    func more() {\n        for k in range(64) {\n'
                  '            self.items.push(vhname(k))\n        }\n    }\n}')
    g.tops.append('object VHLib {\n    var b: shared VHBook\n    var s: shared VHShelf\n'
                  '    init(b: shared VHBook) {\n        self.b = b\n'
                  '        self.s = shared VHShelf()\n    }\n}')
    g.tops.append('val vhb: shared VHBook = shared VHBook()')
    g.tops.append('var vhlib: VHLib = VHLib(vhb)')
    g.tops.append('var vhs: [shared VHBook] = [vhb]')
    g.tops.append('func vhpick() -> shared VHBook {\n    return vhb\n}')

    b = Body()
    made = set()

    def handle(reach, tag):
        """The expression for a handle to the book, and what `main` declares for it."""
        if reach == 'name':
            return 'vhb'
        if reach == 'gfield':
            return 'vhlib.b'
        if reach == 'gelem':
            return 'vhs[0]'
        if reach == 'result':
            return 'vhpick()'
        if reach == 'lfield':
            if 'l' not in made:
                made.add('l')
                b.line('val vhl = VHLib(vhb)')
            return 'vhl.b'
        if reach == 'bound':
            b.line(f'val vh{tag} = vhlib.b')
            return f'vh{tag}'
        b.line(f'var vh{tag}: shared VHBook = shared VHBook()')
        b.line(f'vh{tag} = vhlib.b')
        return f'vh{tag}'

    recv = handle(view, 'r') if view_in_main else handle(view, 'r0')
    if near == 'inline':
        b.line('var vhplain = VHBook()')
        recv = 'vhplain'
    elif near == 'private':
        b.line('val vhown: shared VHBook = shared VHBook()')
        recv = 'vhown'
    elif near == 'two_fresh':
        b.line('val vhx: shared VHBook = shared VHBook()')
        recv = 'vhx'
    if near == 'two_fresh':
        b.line('val vhy: shared VHBook = shared VHBook()')
        target = 'vhy'
    elif near == 'other_type':
        target = 'vhlib.s'
    else:
        target = handle(chg, 'c') if chg_in_main else handle(chg if chg in everywhere else 'gfield', 'c0')
    method = {'other_field': 'note', 'in_place': 'set_first'}.get(near, 'more')

    def direct(t):
        if near == 'other_field':
            return f'for k in range(64) {{\n    {t}.notes.push(vhname(k))\n}}'
        if what == 'assign':
            return f'{t}.items = [vhname(7)]'
        return f'for k in range(64) {{\n    {t}.items.push(vhname(k))\n}}'

    # the function that changes, by name: written with a handle every
    # function can reach
    far = target if (target.startswith(('vhb', 'vhlib', 'vhs', 'vhpick'))) else 'vhlib.b'
    if far_form == 'loopvar':
        g.tops.append(f'func vhchg() {{\n    for h in vhs {{\n        h.{method}()\n    }}\n}}')
    elif far_form == 'arm':
        g.tops.append('enum VHSlot { Empty, Full(shared VHBook) }')
        g.tops.append('var vhslot: VHSlot = VHSlot.Full(vhb)')
        g.tops.append('func vhchg() {\n    match vhslot {\n'
                      f'        VHSlot.Full(e) -> {{ e.{method}() }}\n'
                      '        VHSlot.Empty -> {}\n    }\n}')
    else:
        g.tops.append(f'func vhchg() {{\n    {far}.{method}()\n}}')
    if route == 'viewarg':
        g.tops.append('func vhshow(v: View[String], f: func() -> Void) {\n    f()\n'
                      '    println(v[0].upper())\n}')
        b.line(f'vhshow({recv}.items.view(), func() {{\n    {target}.{method}()\n}})')
    elif route == 'lambda':
        b.line(f'{recv}.flush(func() {{\n    {target}.{method}()\n}})')
    elif route == 'direct':
        body = '\n'.join('    ' + x for x in direct(target).split('\n'))
        b.line(f'{recv}.flush(func() {{\n{body}\n}})')
    elif route == 'named':
        b.line(f'{recv}.flush(vhchg)')
    elif route == 'byname':
        b.line(f'{recv}.flushn()')
    elif route == 'hand':
        g.tops.append(f'func vhhold(f: func() -> Void) {{\n    {recv}.flush(f)\n}}')
        b.line('vhhold(vhchg)')
    elif route == 'takes':
        g.tops.append(f'func vhchgb(o: shared VHBook) {{\n    o.{method}()\n}}')
        given = far if near != 'other_type' else 'vhlib.b'
        g.tops.append('func vhholdt(f: func(shared VHBook) -> Void) {\n'
                      f'    {recv}.flush(func() {{\n        f({given})\n    }})\n}}')
        b.line('vhholdt(vhchgb)')
        if near == 'other_type':
            # the function that is given changes a book all the same
            near = None
            g.tags[-1] = 'breaks'
    else:
        if near in ('other_field', 'other_type', 'in_place'):
            # `flushb` adds to the list of the handle it is given
            near = None
            g.tags[-1] = 'breaks'
            target = handle(chg, 'c2') if target == 'vhlib.s' else target
        b.line(f'{recv}.flushb({target})')
    b.line('println("{vhb.items.len()} {vhb.notes.len()} {vhlib.s.items.len()}")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = False
    return b
def area_viewgivenfn(g):
    """`viewread` with the view held by a function that runs a function it
    is given, reached through a function value (#2570). `hr` is how: the
    function value is a parameter of the function that makes the call
    (`param`), of a function two calls up (`chain`), is read out of a field,
    a list, a `var` or the result of a call (`field`, `elem`, `var`,
    `result`), is a parameter that is given one read out of a field
    (`param_stored`), or the function that makes the call is itself behind
    a function value that is given the holder (`giver_stored`) or is run by
    `forEach` over a list that holds the holder (`stage`), or the holder is
    run by `forEach` over a list of functions (`stage_holder`). `gk` is
    what is given: a function by name (`named`), a `lambda`, a function the
    function around the call was given (`param`), one read out of a field
    (`stored`). The near miss `idle` gives a function that changes nothing.
    See area_viewread."""
    return area_viewread(g, routes='given')


def area_viewbeside(g):
    """A function value that is given a `shared` handle beside a function,
    with a view of what lies behind the handle held by the function behind
    the value while it runs that function (#2645). A view is not taken
    through a handle (E0370), so it is taken in a method of the object.

    `src` is what the view is of: a list field (`list`), the bytes of a
    String field (`text`), a list in an object in a field (`nested`).
    `hr` is how the holder is reached: the function value is a parameter of
    the function that makes the call (`param`) or of one further up
    (`chain`), is read out of a field, a list, a `var` or the result of a
    call (`field`, `elem`, `var`, `result`), is a parameter that is given
    one read out of a field (`param_stored`); or the holder is what is
    given, to a function that gives it the handle and a lambda (`giver`),
    which may itself be read out of a field (`giver_stored`) and may make
    the handle (`holder_stored`, and `giver_only` with the giver a
    parameter); or the call is in a lambda that runs later, with the handle
    its parameter (`later`); or the handle is a global that reaches the
    call as a parameter of the function that names the holder
    (`through`); or the holder is bound to a `val` in a function that
    hands its own handle and function parameter to it (`val`); or the
    holder gives its view to the function it runs, a lambda written at the
    call (`giveview`) or one that runs a function parameter of the function
    around it (`giveview_param`). `hk` is the handle: a local, a second
    name of one (`alias`), a global, a parameter, one made by the function
    that makes the call (`made`). `gk` is what is given: a `lambda`, one
    `bound` to a `val`, a lambda that gives the handle to a function that
    changes behind it (`lambda_fn`), a function by name that changes
    behind a global handle (`named`), a function the function around the
    call was given (`param`).

    Near misses: what is given changes another object (`other`), only reads
    (`read`), changes a number behind the handle (`inplace`) or nothing
    (`idle`); the holder reads the view before it runs the function
    (`before`) or holds none (`plain`); for a holder that gives its view,
    the lambda reads the view before the change or not at all. Exact where a caller names the
    holder. A function value read out of storage is taken to hold a view
    of everything behind the handle it is given, and a function that holds
    a view behind a handle it is given while it runs a function it is given
    is not given to one at all: those near misses are rejected and run
    clean (`g.stale_only`)."""
    g.family = 'elemwrite'
    src = g.pick('list', 'list', 'text', 'nested')
    hr = g.pick('param', 'param', 'chain', 'field', 'field', 'elem', 'var', 'result',
                'param_stored', 'giver', 'giver_stored', 'holder_stored', 'giver_only', 'later',
                'through')
    hk = g.pick('local', 'local', 'alias', 'global', 'param', 'made')
    gk = g.pick('lambda', 'lambda', 'bound', 'lambda_fn', 'named', 'param')
    near = g.pick(None, None, None, None, None, None, 'other', 'read', 'inplace', 'idle',
                  'before', 'plain')
    stored = hr in ('field', 'elem', 'var', 'result')
    givers = hr in ('giver', 'giver_stored', 'holder_stored', 'giver_only')
    # what the shapes allow
    if hr == 'later':
        gk = 'param'
        hk = g.pick('local', 'alias', 'global')
    if hr == 'through':
        gk = 'named'
    if givers:
        gk = 'lambda'
        hk = 'made' if hr in ('holder_stored', 'giver_only') else g.pick('local', 'global')
        if near == 'other':
            near = 'read'
    elif hr == 'chain':
        gk = 'param'
    if not givers:
        if gk == 'named':
            hk = 'global'
        if hk == 'made':
            # only the function that makes the handle can change behind it
            if gk == 'param':
                gk = 'lambda'
            if stored or hr == 'param_stored':
                hr = 'param'
                stored = False
        if hk == 'param' and (stored or gk == 'param'):
            hk = 'local'
        if stored and gk == 'param':
            gk = 'lambda'
    # Three more routes, drawn from a copy of the stream, so the programs
    # of the other seeds are the ones they were before it was drawn.
    side = random.Random()
    side.setstate(g.rng.getstate())
    twist = side.choice((None, None, None, None, None, 'val', 'giveview', 'giveview_param'))
    if twist:
        hr = twist
        stored = False
        givers = False
        if hk in ('param', 'made'):
            hk = 'local'
        if gk == 'param' or twist == 'giveview':
            gk = 'lambda'
        if gk == 'named':
            hk = 'global'
        if twist != 'val' and src == 'text':
            src = 'list'
    g.tag('viewbeside', hr, hk, gk, src, near or 'breaks')

    ft = 'func() -> Void'
    ht = f'func(shared VHBook, {ft}) -> Void'
    take, read, change = {
        'list': ('self.items.view()', 'println(v[0].upper())',
                 'for k in range(64) {\n            self.items.push(vhname(k))\n        }'),
        'text': ('self.title.bytes()', 'println("{v[0]}")', 'self.title = vhname(4)'),
        'nested': ('self.inner.rows.view()', 'println(v[0].upper())', 'self.inner = VHInner(5)'),
    }[src]
    top(g, 'func vhname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    top(g, 'object VHInner {\n    var rows: [String]\n    init(i: Int) {\n'
           '        self.rows = [vhname(i), vhname(i + 1)]\n    }\n}')
    flush = ['        val v = ' + take]
    if near == 'before':
        flush += ['        ' + read, '        f()']
    else:
        flush += ['        f()', '        ' + read]
    top(g, 'object VHBook {\n    var items: [String]\n    var title: String\n'
           '    var inner: VHInner\n    var count: Int\n    init() {\n'
           '        self.items = [vhname(30), vhname(31)]\n        self.title = vhname(3)\n'
           '        self.inner = VHInner(1)\n        self.count = 0\n    }\n'
           f'    func flush(f: {ft}) {{\n' + '\n'.join(flush) + '\n    }\n'
           + (f'    func give(f: func(View[String]) -> Void) {{\n        val v = {take}\n'
              '        f(v)\n    }\n' if hr in ('giveview', 'giveview_param') else '') +
           f'    func change() {{\n        {change}\n    }}\n'
           '    func bump() {\n        self.count += 1\n    }\n'
           '    func peek() {\n        println("{self.items.len()} {self.count}")\n    }\n}')
    if near == 'plain':
        top(g, f'func vhhold(b: shared VHBook, f: {ft}) {{\n    f()\n    b.peek()\n}}')
    else:
        top(g, f'func vhhold(b: shared VHBook, f: {ft}) {{\n    b.flush(f)\n}}')
    top(g, f'func vhplain(b: shared VHBook, f: {ft}) {{\n    f()\n    b.peek()\n}}')
    top(g, 'func vhchg(b: shared VHBook) {\n    b.change()\n}')
    if hk == 'global' or gk == 'named':
        top(g, 'val vhg: shared VHBook = shared VHBook()')
        top(g, 'val vhg2: shared VHBook = shared VHBook()')

    far = []

    def does(name):
        """What the function that is given does, with the handle `name`."""
        if near == 'other':
            if name == 'vhg':
                far.append(True)
            return 'vhg2.change()' if name == 'vhg' else 'vhc.change()'
        if near == 'read':
            return f'{name}.peek()'
        if near == 'inplace':
            return f'{name}.bump()'
        if near == 'idle':
            return 'println("idle")'
        return f'vhchg({name})' if gk == 'lambda_fn' else f'{name}.change()'

    def given(name, pre):
        """The function argument, written where the handle is `name`."""
        if gk == 'named':
            top(g, 'func vhwork() {\n    ' + does('vhg') + '\n}')
            return 'vhwork'
        if gk == 'bound':
            pre.line('val vhf = func() {\n    ' + does(name) + '\n}')
            return 'vhf'
        return 'func() {\n    ' + does(name) + '\n}'

    b = Body()
    # the handle where the program starts, and its second name
    if hk in ('local', 'alias', 'param'):
        b.line('val vhb = shared VHBook()')
    if hk == 'alias':
        b.line('val vhb2 = vhb')
    if near == 'other' and hk != 'global':
        b.line('val vhc = shared VHBook()')
    mine = 'vhg' if hk == 'global' else 'vhb'
    second = 'vhb2' if hk == 'alias' else mine
    if givers:
        # the holder is what is given, and the giver changes behind the
        # handle it hands it
        gt = f'func(shared VHBook, {ht}) -> Void'
        if hr in ('holder_stored', 'giver_only'):
            mt = f'func({ht}) -> Void'
            top(g, f'func vhmk(h: {ht}) {{\n    val b = shared VHBook()\n    h(b, func() {{\n'
                   f'        {does("b")}\n    }})\n}}')
            if hr == 'giver_only':
                top(g, f'func vhgg(m: {mt}) {{\n    m(vhhold)\n}}')
                b.line('vhgg(vhmk)')
            else:
                top(g, f'object VHKeep3 {{\n    var h: {mt}\n    init(h: {mt}) {{\n'
                       '        self.h = h\n    }\n}')
                b.line('val vhk3 = VHKeep3(vhmk)')
                b.line('vhk3.h(vhhold)')
        else:
            top(g, f'func vhgiver(b: shared VHBook, h: {ht}) {{\n    h(b, func() {{\n'
                   f'        {does("b")}\n    }})\n}}')
            if hr == 'giver':
                top(g, f'func vhgo2(r: {gt}, b: shared VHBook) {{\n    r(b, vhhold)\n}}')
                b.line(f'vhgo2(vhgiver, {mine})')
            else:
                top(g, f'object VHKeep2 {{\n    var h: {gt}\n    init(h: {gt}) {{\n'
                       '        self.h = h\n    }\n}')
                b.line('val vhk2 = VHKeep2(vhgiver)')
                b.line(f'vhk2.h({mine}, vhhold)')
    elif stored:
        if hr == 'field':
            top(g, f'object VHKeep {{\n    var h: {ht}\n    init(h: {ht}) {{\n'
                   '        self.h = h\n    }\n}')
            b.line('val vhk = VHKeep(vhhold)')
            value = 'vhk.h'
        elif hr == 'elem':
            b.line(f'val vhs: [{ht}] = [vhhold]')
            value = 'vhs[0]'
        elif hr == 'var':
            b.line(f'var vhv: {ht} = vhplain')
            b.line('vhv = vhhold')
            value = 'vhv'
        else:
            top(g, f'func vhpick() -> {ht} {{\n    return vhhold\n}}')
            value = 'vhpick()'
        fn = given(second, b)
        b.line(f'{value}({mine}, {fn})')
    elif hr == 'later':
        # the call is in a lambda that runs later: its parameter is the
        # handle, and the function is one the function around it was given
        top(g, f'func vhgo(r: {ht}, b: shared VHBook, f: {ft}) {{\n    r(b, f)\n}}')
        top(g, f'func vhbind(f: {ft}) -> func(shared VHBook) -> Void {{\n'
               '    return func(x: shared VHBook) {\n        vhgo(vhhold, x, f)\n    }\n}')
        fn = given(second, b)
        b.line(f'val vhl = vhbind({fn})')
        b.line(f'vhl({mine})')
    elif hr == 'val':
        top(g, f'func vhw(x: shared VHBook, f: {ft}) {{\n    val vhh = vhhold\n    vhh(x, f)\n}}')
        fn = given(second, b)
        b.line(f'vhw({mine}, {fn})')
    elif hr in ('giveview', 'giveview_param'):
        vt = 'func(View[String]) -> Void'
        top(g, f'func vhshow(b: shared VHBook, f: {vt}) {{\n    b.give(f)\n}}')
        top(g, f'func vhgov(r: func(shared VHBook, {vt}) -> Void, b: shared VHBook, f: {vt}) {{\n'
               '    r(b, f)\n}')
        act = does(second) if hr == 'giveview' else 'g()'
        if near == 'before':
            steps = [read, act]
        elif near == 'plain':
            steps = [act]
        else:
            steps = [act, read]
        if hr == 'giveview':
            b.line(f'vhgov(vhshow, {mine}, func(v: View[String]) {{\n    '
                   + '\n    '.join(steps) + '\n})')
        else:
            top(g, f'func vhz(x: shared VHBook, g: {ft}) {{\n'
                   '    vhgov(vhshow, x, func(v: View[String]) {\n        '
                   + '\n        '.join(steps) + '\n    })\n}')
            fn = given(second, b)
            b.line(f'vhz({mine}, {fn})')
    elif hr == 'through':
        top(g, f'func vhgo(r: {ht}, b: shared VHBook, f: {ft}) {{\n    r(b, f)\n}}')
        fn = given('vhg', b)
        top(g, f'func vhwith(x: shared VHBook) {{\n    vhgo(vhhold, x, {fn})\n}}')
        b.line('vhwith(vhg)')
    else:
        # the function value is a parameter of `vhgo`
        inner = Body()
        if hk == 'made':
            inner.line('val b = shared VHBook()')
            if near == 'other':
                inner.line('val vhc = shared VHBook()')
            fn = given('b', inner)
            inner.line(f'r(b, {fn})')
            top(g, f'func vhgo(r: {ht}) {{\n' + '\n'.join(inner.lines) + '\n}')
            call = 'vhgo({R})'
        elif gk == 'param':
            inner.line('r(b, f)')
            top(g, f'func vhgo(r: {ht}, b: shared VHBook, f: {ft}) {{\n'
                   + '\n'.join(inner.lines) + '\n}')
            fn = given(second, b)
            call = f'vhgo({{R}}, {mine}, {fn})'
            if hr == 'chain':
                top(g, f'func vhmid(q: {ht}, b: shared VHBook, f: {ft}) {{\n'
                       '    vhgo(q, b, f)\n}')
                call = f'vhmid({{R}}, {mine}, {fn})'
        else:
            # the lambda is written in `vhgo`, on its parameter
            if near == 'other' and gk != 'named':
                inner.line('val vhc = shared VHBook()')
            fn = given('vhg' if gk == 'named' else 'b', inner)
            inner.line(f'r(b, {fn})')
            top(g, f'func vhgo(r: {ht}, b: shared VHBook) {{\n' + '\n'.join(inner.lines) + '\n}')
            call = f'vhgo({{R}}, {mine})'
        if hr == 'param_stored':
            top(g, f'object VHKeep {{\n    var h: {ht}\n    init(h: {ht}) {{\n'
                   '        self.h = h\n    }\n}')
            b.line('val vhk = VHKeep(vhhold)')
            b.line(call.replace('{R}', 'vhk.h'))
        else:
            b.line(call.replace('{R}', 'vhhold'))
    b.line('println("done")')

    harmless_given = near in ('other', 'read', 'inplace', 'idle')
    harmless_holder = near in ('before', 'plain')
    if hr in ('giver_stored', 'holder_stored'):
        # the holder is given to a function value read out of storage: not
        # at all when it holds a view behind a handle while it runs what it
        # is given
        g.safe = harmless_holder
    elif hr == 'later':
        # the lambda is read with what the function around it was given;
        # only a change of another global is taken for one of the handle
        g.safe = near is not None and not far
    elif stored or hr == 'param_stored':
        # everything behind the handle is taken to be held; a change of a
        # global is one the function behind the value may hold a view of
        # by itself (#2570)
        g.safe = harmless_given and not far
    else:
        g.safe = near is not None
    coarse = near is not None and not g.safe
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = coarse
    return b


def area_viewplaces(g):
    """A function with a name that is given to a function parameter and
    called there with handles, or a view and a handle, and no function
    (#2666): it holds a view of what lies behind one while it changes what
    lies behind another, or a global, and the call through the parameter
    gives it one object for both. A view is not taken through a handle
    (E0370), so it is taken in a method of the object.

    `src` is what the view is of: a list field (`list`), the bytes of a
    String field (`text`), a list in an object in a field (`nested`).
    `fk` is the function: it holds the view behind its first handle while
    it changes behind its second (`two`), gives its handles to a holder,
    the second inside a lambda (`inner`), holds the view behind its handle
    while it changes a global (`global`), is given the view and a
    handle, changes behind the handle and reads the view (`view`; on a
    copy of the stream the view is a `var` that is one of two views), or
    only changes behind its handle while the method that calls the
    parameter holds the view (`held`). For `held`, a copy of the stream
    draws how the method and the function meet (`hs`): the handle is a local
    of a function that hands its parameter on (`local`), the function that
    calls the method is itself given as a value (`holder`), the view is held
    across a call of a function that calls one argument with the other,
    given the parameter (`across`) or the function by name (`named`), the
    function given makes its change through a function it gives by name
    (`hands`), the method runs a function that calls what it is given
    (`runs`), the function that hands a local on is given as a value and
    called with the function alone (`alone`), the function given changes a
    global through a function it gives by name, two functions down, the
    second given with nothing (`gives`), the handle is made where it is
    given to a function that gives it as the receiver and as the argument
    (`temp`), a closure that the method runs under its view changes the
    global through a function it gives by name (`closure`).
    `rt` is how it reaches the call: the function parameter is called with
    two handle parameters (`param`) or with one twice (`same`), is handed
    on to a function that calls it (`chain`), is bound to a `val` (`val`),
    is called in a lambda that the function runs (`lambda`), is a parameter
    of a method (`method`); the function is named by a function that gives
    it to its own function parameter (`fn_on`); the handles are parameters
    of the function that names it (`up`); the handle is a local of the
    function that calls the parameter (`made`). `hk` is the handle where
    the program starts: a `local`, a second name of one (`alias`), a
    `global`.

    Near misses: two objects (`other`), a function that only reads
    (`read`), that changes a number (`inplace`), or that reads the view
    before the change (`before`). The rule is exact: every break is
    rejected and reads freed memory when built without the checker, every
    near miss is accepted and runs clean, bar two shapes with two objects
    that a "may" rule rejects (see `coarse` below). (One handle given for two
    parameters of a function that calls a function value with both is
    rejected by the operand rule whatever the function does, #2687: those
    near misses are drawn with the parameter called with one handle
    twice.)"""
    g.family = 'elemwrite'
    src = g.pick('list', 'list', 'text', 'nested')
    fk = g.pick('two', 'two', 'inner', 'global', 'view', 'held')
    rt = g.pick('param', 'same', 'chain', 'val', 'lambda', 'method', 'fn_on', 'up', 'made')
    hk = g.pick('local', 'local', 'alias', 'global')
    near = g.pick(None, None, None, None, None, None, 'other', 'read', 'inplace', 'before')
    # what the shapes allow
    if fk == 'view':
        if src == 'text':
            src = 'list'
    if fk in ('view', 'held') and rt not in ('param', 'chain', 'up'):
        rt = 'param'
    if fk == 'global':
        hk = 'global'
        if rt == 'made':
            rt = 'param'
    if rt == 'made':
        hk = 'local'
    if rt == 'same' and near == 'other':
        rt = 'param'
    if near in ('read', 'inplace', 'before') and fk in ('two', 'inner', 'global') and \
            rt not in ('same', 'made'):
        rt = 'same'
    if near == 'other' and fk == 'global':
        # one handle that is not the global, twice
        rt = 'same'
    # On a copy of the stream, so the programs of the other seeds are the
    # ones they were before it was drawn.
    side = random.Random()
    side.setstate(g.rng.getstate())
    var_view = fk == 'view' and src == 'list' and side.choice((False, True))
    hs = side.choice((None, None, 'local', 'holder', 'across', 'named', 'hands', 'runs',
                      'alone', 'gives', 'temp', 'closure')) if fk == 'held' else None
    if hs == 'holder' and near in ('read', 'inplace', 'before'):
        # (one handle for two parameters of a function that calls a function
        # value with both: #2687)
        hs = 'across'
    if hs in ('local', 'alone', 'temp'):
        hk = 'local'
    if hs in ('gives', 'closure'):
        hk = 'global'
    g.tag('viewplaces', fk, rt, hk, src, near or 'breaks', 'var' if var_view else 'val',
          hs or 'plain')

    take, read, change = {
        'list': ('self.items.view()', 'println(v[0].upper())',
                 'for k in range(64) {\n            self.items.push(vpname(k))\n        }'),
        'text': ('self.title.bytes()', 'println("{v[0]}")', 'self.title = vpname(4)'),
        'nested': ('self.inner.rows.view()', 'println(v[0].upper())', 'self.inner = VPInner(5)'),
    }[src]

    def act(o):
        if near == 'read':
            return f'{o}.peek()'
        if near == 'inplace':
            return f'{o}.bump()'
        return f'{o}.change()'

    def steps(first, pad):
        order = [read, first] if near == 'before' else [first, read]
        return ''.join(pad + x + '\n' for x in order)

    ht = 'shared VPBook'
    t2 = f'func({ht}, {ht}) -> Void'
    tv = f'func(View[String], {ht}) -> Void'
    top(g, 'func vpname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    top(g, 'object VPInner {\n    var rows: [String]\n    init(i: Int) {\n'
           '        self.rows = [vpname(i), vpname(i + 1)]\n    }\n}')
    top(g, 'object VPBook {\n    var items: [String]\n    var title: String\n'
           '    var inner: VPInner\n    var count: Int\n    var spare: [String]\n    init() {\n'
           '        self.items = [vpname(30), vpname(31)]\n        self.title = vpname(3)\n'
           '        self.spare = [vpname(40), vpname(41)]\n'
           '        self.inner = VPInner(1)\n        self.count = 0\n    }\n'
           f'    func change() {{\n        {change}\n    }}\n'
           '    func bump() {\n        self.count += 1\n    }\n'
           '    func peek() {\n        println("{self.items.len()} {self.count}")\n    }\n'
           f'    func both(o: {ht}) {{\n        val v = {take}\n' + steps(act('o'), '        ')
           + '    }\n'
           f'    func flush(f: func() -> Void) {{\n        val v = {take}\n'
           + steps('f()', '        ') + '    }\n'
           + (f'    func give_to(r: {tv}, q: {ht}) {{\n'
              + ('        var v = self.spare.view()\n        if self.count == 0 {\n'
                 f'            v = {take}\n        }}\n' if var_view else
                 f'        val v = {take}\n')
              + '        r(v, q)\n    }\n' if fk == 'view' else '')
           + (f'    func held(q: func({ht}) -> Void, o: {ht}) {{\n        val v = {take}\n'
              + steps('q(o)', '        ') + '    }\n' if fk == 'held' else '')
           + (f'    func held_across(q: func({ht}) -> Void, o: {ht}) {{\n        val v = {take}\n'
              + steps('vpap1(q, o)', '        ') + '    }\n' if hs == 'across' else '')
           + (f'    func held_named(o: {ht}) {{\n        val v = {take}\n'
              + steps('vpap1(vpw, o)', '        ') + '    }\n' if hs == 'named' else '')
           + (f'    func held_runs(q: func(func({ht}) -> Void, {ht}) -> Void, '
              f'r: func({ht}) -> Void, o: {ht}) {{\n        val v = {take}\n'
              + steps('q(r, o)', '        ') + '    }\n' if hs == 'runs' else '') + '}')
    if hk == 'global' or fk == 'global':
        top(g, f'val vpg: {ht} = shared VPBook()')
    # the function that is given
    if fk == 'two':
        top(g, f'func vpw(x: {ht}, y: {ht}) {{\n    x.both(y)\n}}')
    elif fk == 'inner':
        top(g, f'func vphold(b: {ht}, f: func() -> Void) {{\n    b.flush(f)\n}}')
        top(g, f'func vpw(x: {ht}, y: {ht}) {{\n    vphold(x, func() {{\n        {act("y")}\n'
               '    })\n}')
    elif fk == 'global':
        top(g, f'func vpw(x: {ht}, y: {ht}) {{\n    x.both(vpg)\n    y.peek()\n}}')
    elif fk == 'held':
        # (the method reads its view before the call for `before`)
        top(g, f'func vpw(o: {ht}) {{\n    ' + ('o.change()' if near == 'before' else act('o'))
               + '\n}')
    else:
        top(g, f'func vpw(v: View[String], q: {ht}) {{\n' + steps(act('q'), '    ') + '}')

    b = Body()
    if hk in ('local', 'alias') and rt != 'made':
        b.line('val vpb = shared VPBook()')
    if hk == 'alias':
        b.line('val vpb2 = vpb')
    h1 = 'vpg' if hk == 'global' else 'vpb'
    h2 = 'vpb2' if hk == 'alias' else h1
    if near == 'other' and rt != 'made':
        b.line('val vpc = shared VPBook()')
        if fk == 'global':
            # a handle that is not the global the function changes
            h1 = 'vpc'
        h2 = 'vpc'
    if fk == 'held' and hs:
        t1 = f'func({ht}) -> Void'
        if hs in ('across', 'named', 'hands', 'runs', 'gives', 'closure'):
            top(g, f'func vpap1(q: {t1}, x: {ht}) {{\n    q(x)\n}}')
        if hs == 'gives':
            top(g, 'func vpap0(q: func() -> Void) {\n    q()\n}')
            top(g, 'func vpgi0() {\n    vpap1(vpw, vpg)\n}')
            top(g, f'func vpgr0(o: {ht}) {{\n    vpap0(vpgi0)\n}}')
            # (the argument is another object: a global that is given and
            # changed by name is lent, whatever the method reads)
            b.line('val vpd = shared VPBook()')
            b.line(f'{h2}.held(vpgr0, vpd)')
        elif hs == 'temp':
            # the handle has no name where it is given
            top(g, f'func vpzp(q: {t1}, n: {ht}) {{\n    '
                   + ('val m = shared VPBook()\n    n.held(q, m)' if near == 'other'
                      else 'n.held(q, n)') + '\n}')
            b.line('vpzp(vpw, shared VPBook())')
        elif hs == 'closure':
            # a closure the method runs under its view changes the global
            # through a function it gives by name
            if near == 'other':
                b.line('val vpd = shared VPBook()')
            b.line('vpg.flush(func() {')
            b.line(f'    vpap1(vpw, {"vpd" if near == "other" else "vpg"})')
            b.line('})')
        elif hs in ('local', 'alone'):
            inner = ['val n = shared VPBook()']
            if near == 'other':
                inner.append('val m = shared VPBook()')
            inner.append('n.held(q, m)' if near == 'other' else 'n.held(q, n)')
            top(g, f'func vpz(q: {t1}) {{\n    ' + '\n    '.join(inner) + '\n}')
            if hs == 'alone':
                top(g, f'func vptopl(r: func({t1}) -> Void, q: {t1}) {{\n    r(q)\n}}')
                b.line('vptopl(vpz, vpw)')
            else:
                b.line('vpz(vpw)')
        elif hs == 'holder':
            top(g, f'func vpz1(q: {t1}, x: {ht}, y: {ht}) {{\n    x.held(q, y)\n}}')
            top(g, f'func vptop(r: func({t1}, {ht}, {ht}) -> Void, q: {t1}, x: {ht}, y: {ht}) {{\n'
                   '    r(q, x, y)\n}')
            b.line(f'vptop(vpz1, vpw, {h1}, {h2})')
        elif hs == 'across':
            b.line(f'{h1}.held_across(vpw, {h2})')
        elif hs == 'named':
            b.line(f'{h1}.held_named({h2})')
        elif hs == 'hands':
            top(g, f'func vpgi(o: {ht}) {{\n    vpap1(vpw, o)\n}}')
            b.line(f'{h1}.held(vpgi, {h2})')
        else:
            b.line(f'{h1}.held_runs(vpap1, vpw, {h2})')
    elif fk == 'held':
        t1 = f'func({ht}) -> Void'
        if rt == 'chain':
            top(g, f'func vpwrap(x: {ht}, q: {t1}, y: {ht}) {{\n    x.held(q, y)\n}}')
            b.line(f'vpwrap({h1}, vpw, {h2})')
        elif rt == 'up':
            top(g, f'func vpz(x: {ht}, y: {ht}) {{\n    x.held(vpw, y)\n}}')
            b.line(f'vpz({h1}, {h2})')
        else:
            b.line(f'{h1}.held(vpw, {h2})')
    elif fk == 'view':
        if rt == 'chain':
            top(g, f'func vpshow(b: {ht}, r: {tv}, q: {ht}) {{\n    b.give_to(r, q)\n}}')
            b.line(f'vpshow({h1}, vpw, {h2})')
        elif rt == 'up':
            top(g, f'func vpz(x: {ht}, y: {ht}) {{\n    x.give_to(vpw, y)\n}}')
            b.line(f'vpz({h1}, {h2})')
        else:
            b.line(f'{h1}.give_to(vpw, {h2})')
    elif rt == 'made':
        inner = ['val b = shared VPBook()']
        if near == 'other':
            inner.append('val c = shared VPBook()')
        inner.append('q(b, c)' if near == 'other' else 'q(b, b)')
        top(g, f'func vpgo(q: {t2}) {{\n    ' + '\n    '.join(inner) + '\n}')
        b.line('vpgo(vpw)')
    elif rt == 'same':
        top(g, f'func vpgo(q: {t2}, x: {ht}) {{\n    q(x, x)\n}}')
        b.line(f'vpgo(vpw, {h1})')
    elif rt == 'method':
        top(g, f'object VPShop {{\n    var n: Int\n    init() {{\n        self.n = 1\n    }}\n'
               f'    func run(q: {t2}, x: {ht}, y: {ht}) {{\n        q(x, y)\n    }}\n}}')
        b.line('var vps = VPShop()')
        b.line(f'vps.run(vpw, {h1}, {h2})')
    else:
        body = {'val': 'val q2 = q\n    q2(x, y)',
                'lambda': 'val l = func() {\n        q(x, y)\n    }\n    l()'}.get(rt, 'q(x, y)')
        top(g, f'func vpgo(q: {t2}, x: {ht}, y: {ht}) {{\n    {body}\n}}')
        if rt == 'chain':
            top(g, f'func vpmid(q: {t2}, x: {ht}, y: {ht}) {{\n    vpgo(q, x, y)\n}}')
            b.line(f'vpmid(vpw, {h1}, {h2})')
        elif rt == 'fn_on':
            top(g, f'func vpfn(r: func({t2}, {ht}, {ht}) -> Void, x: {ht}, y: {ht}) {{\n'
                   '    r(vpw, x, y)\n}')
            b.line(f'vpfn(vpgo, {h1}, {h2})')
        elif rt == 'up':
            top(g, f'func vpz(x: {ht}, y: {ht}) {{\n    vpgo(vpw, x, y)\n}}')
            b.line(f'vpz({h1}, {h2})')
        else:
            b.line(f'vpgo(vpw, {h1}, {h2})')
    b.line('println("done")')

    # Two near misses with two objects that a "may" rule rejects and that
    # run clean (`g.stale_only`): the function is given to a function
    # parameter by a function (`fn_on`), which is a value that is kept for
    # a function with a clash between its handle parameters (#2666, the
    # stored route); and the function reaches the method that holds the
    # view through another function (`runs`, `across`, `closure`,
    # `named`), where what it changes behind its handle is taken to be
    # some object of the type (#2646), unless the handle of the view is a
    # local that is only ever the object of a call (no other handle to its
    # object exists).
    coarse = near == 'other' and (rt == 'fn_on' or
                                  (hs in ('runs', 'across', 'closure', 'named') and
                                   hk != 'local'))
    g.safe = near is not None and not coarse
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = coarse
    return b


def area_viewlambdarun(g):
    """A lambda that is run with places, with a view held behind one of
    them while what is behind another is changed (#2677). The view is taken
    in a method of the object (a view is not taken through a handle, E0370)
    and the method changes behind the handle it is given, so the lambda
    `func(x, y) { x.hold(y) }` is wrong exactly when it is run with one
    object for both.

    `route` is how the lambda is run: called by the name of its `val`
    (`name`), bound and given to a function that calls it with its
    parameters (`given`) or written at that call (`written`), given to a
    function that hands it on to that one (`handed`), called by another
    bound lambda with its own parameters (`nested`), with the call of the
    method in a lambda inside it that captured the parameters (`inner`),
    written in a function that calls it with its own two handle parameters
    (`param`) or gives it with them to the function that calls it
    (`param_given`): the clash is then that function's, at its call. With
    `bound_in_given` the view is held by a holder that runs a lambda it is
    given, and that lambda calls a bound lambda with the handle (the bound
    lambda of #2646). With `holder` the function that calls its function
    parameter with the handles is itself a lambda, called by name with a
    function by name or a lambda, and with `again` the lambda it is given
    runs the holder once more with that; with `inner_called` the lambda takes one
    handle and calls a lambda inside it, which captured that parameter,
    with the other. `hk` is how the two places are one: the same name
    (`same`), a `val` copy of the handle (`alias`), a global (`global`), or
    the lambda takes one handle and captured the other (`capture`). `flip`:
    the view is held behind the second of the two. `src` is what the view
    is of: a list field (`list`), the bytes of a String field (`text`), a
    list in an object in a field (`nested`).

    Near misses, all exact: two objects (`other`), the view is read before
    the change (`before`), the change is of a number (`inplace`), nothing
    is changed (`read`). One handle given twice to a function with a name
    that calls its function parameter with both is rejected whatever the
    function given does (#2687): the last three near misses are drawn with
    a captured handle there."""
    g.family = 'elemwrite'
    src = g.pick('list', 'list', 'text', 'nested')
    route = g.pick('name', 'name', 'given', 'written', 'handed', 'nested', 'inner', 'param',
                   'param_given', 'bound_in_given', 'holder', 'holder', 'inner_called',
                   'again')
    hk = g.pick('same', 'same', 'alias', 'global', 'capture')
    flip = g.pick(False, False, True)
    near = g.pick(None, None, None, None, None, None, 'other', 'before', 'inplace', 'read')
    if route in ('bound_in_given', 'inner_called') and hk == 'capture':
        hk = 'same'
    if route in ('given', 'written', 'handed', 'param_given') and \
            near in ('before', 'inplace', 'read'):
        hk = 'capture'
    # what the lambda that is the holder is given: a function by name (which
    # captures nothing) or a lambda
    named = route in ('holder', 'again') and hk != 'capture' and g.pick(True, False)
    g.tag('viewlambdarun', route, hk, src, 'flip' if flip else 'straight', near or 'breaks')

    take, read, change = {
        'list': ('self.items.view()', 'println(v[0].upper())',
                 'for k in range(64) {\n            self.items.push(vlname(k))\n        }'),
        'text': ('self.title.bytes()', 'println("{v[0]}")', 'self.title = vlname(4)'),
        'nested': ('self.inner.rows.view()', 'println(v[0].upper())', 'self.inner = VLInner(5)'),
    }[src]
    does = {'inplace': 'bump', 'read': 'peek'}.get(near, 'change')
    top(g, 'func vlname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    top(g, 'object VLInner {\n    var rows: [String]\n    init(i: Int) {\n'
           '        self.rows = [vlname(i), vlname(i + 1)]\n    }\n}')
    if route == 'bound_in_given':
        steps = ['f()', read]
    else:
        steps = [f'o.{does}()', read]
    if near == 'before':
        steps.reverse()
    held = '\n'.join('        ' + x for x in ['val v = ' + take] + steps)
    top(g, 'object VLBook {\n    var items: [String]\n    var title: String\n'
           '    var inner: VLInner\n    var count: Int\n    init() {\n'
           '        self.items = [vlname(30), vlname(31)]\n        self.title = vlname(3)\n'
           '        self.inner = VLInner(1)\n        self.count = 0\n    }\n'
           + ('    func flush(f: func() -> Void) {\n' if route == 'bound_in_given'
              else '    func hold(o: shared VLBook) {\n') + held + '\n    }\n'
           f'    func change() {{\n        {change}\n    }}\n'
           '    func bump() {\n        self.count += 1\n    }\n'
           '    func peek() {\n        println("{self.items.len()} {self.count}")\n    }\n}')
    if hk == 'global':
        top(g, 'val vlg: shared VLBook = shared VLBook()')

    b = Body()
    first = 'vlg' if hk == 'global' else 'vlb'
    if hk != 'global':
        b.line('val vlb = shared VLBook()')
    second = first
    if near == 'other':
        b.line('val vlc = shared VLBook()')
        second = 'vlc'
    elif hk == 'alias':
        b.line('val vlb2 = vlb')
        second = 'vlb2'

    if route == 'bound_in_given':
        top(g, 'func vlhold(b: shared VLBook, f: func() -> Void) {\n    b.flush(f)\n}')
        b.line(f'val vlg1 = func(x: shared VLBook) {{\n    x.{does}()\n}}')
        b.line(f'vlhold({first}, func() {{\n    vlg1({second})\n}})')
    else:
        one = hk == 'capture'
        ft = 'func(shared VLBook) -> Void' if one else 'func(shared VLBook, shared VLBook) -> Void'
        sig = 'x: shared VLBook' if one else 'x: shared VLBook, y: shared VLBook'
        hp = 'x: shared VLBook' if one else 'x: shared VLBook, y: shared VLBook'
        ha = 'x' if one else 'x, y'
        in_function = route in ('param', 'param_given')

        def core(captured):
            a, c = ('x', captured) if one else ('x', 'y')
            if flip:
                a, c = c, a
            return f'{a}.hold({c})'

        def lam(captured, name='x'):
            if route == 'inner':
                return (f'func({sig}) {{\n    val vli = func() {{\n        {core(captured)}\n    }}\n'
                        '    vli()\n}')
            return f'func({sig}) {{\n    {core(captured)}\n}}'

        if route in ('given', 'written', 'handed', 'param_given'):
            top(g, f'func vlap(q: {ft}, {hp}) {{\n    q({ha})\n}}')
        if route == 'handed':
            top(g, f'func vlmid(q: {ft}, {hp}) {{\n    vlap(q, {ha})\n}}')

        def run(pre, captured, args):
            """The statements that run the lambda with `args`."""
            if route in ('written', 'param_given'):
                pre.line(f'vlap({lam(captured)}, {args})')
                return
            if route in ('holder', 'again'):
                pre.line(f'val vlh = func(q: {ft}, {hp}) {{\n    q({ha})\n}}')
                if named:
                    top(g, f'func vlw({sig}) {{\n    {core(captured)}\n}}')
                given = 'vlw' if named else lam(captured)
                if route == 'again':
                    # the lambda the holder is given runs the holder again
                    given = f'func({sig}) {{\n    vlh({given}, {ha})\n}}'
                pre.line(f'vlh({given}, {args})')
                return
            if route == 'inner_called':
                a, c = ('y', 'x') if flip else ('x', 'y')
                pre.line('val vll = func(x: shared VLBook) {\n'
                         f'    val vlm = func(y: shared VLBook) {{\n        {a}.hold({c})\n    }}\n'
                         f'    vlm({args.split(", ")[1]})\n}}')
                pre.line(f'vll({args.split(", ")[0]})')
                return
            pre.line(f'val vll = {lam(captured)}')
            if route == 'nested':
                pre.line(f'val vlm = func({sig.replace("x:", "p:").replace("y:", "q:")}) {{\n'
                         f'    vll({"p" if one else "p, q"})\n}}')
                pre.line(f'vlm({args})')
            elif route == 'given':
                pre.line(f'vlap(vll, {args})')
            elif route == 'handed':
                pre.line(f'vlmid(vll, {args})')
            else:
                pre.line(f'vll({args})')

        if in_function:
            inner = Body()
            run(inner, 'p', 'q' if one else 'p, q')
            top(g, 'func vlz(p: shared VLBook, q: shared VLBook) {\n' + '\n'.join(inner.lines)
                   + '\n}')
            b.line(f'vlz({first}, {second})')
        else:
            run(b, first, second if one else f'{first}, {second}')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = False
    return b


def area_viewclosure(g):
    """A closure that is written in a function, given to one function
    parameter of it and calls another with a handle (#2697). Where the
    function is called, the function named for the first holds a view of a
    list behind a global handle while it runs what it is given, and the
    function named for the second changes what its handle leads to: the
    closure makes that change under the view when the handle is the global.
    A view is not taken through a handle (E0370), so it is taken in a method
    of the object.

    `src` is what the view is of: a list field (`list`), the bytes of a
    String field (`text`), a list in an object in a field (`nested`).
    `reach` is how the closure comes to the call: it calls the parameter
    (`direct`), calls a lambda it bound that does (`nested`), is bound to a
    `val` before it is given (`bound`), gives the parameter and the handle
    to a function that calls the one with the other (`helper`), calls a
    `val` the parameter was bound to (`copy`), calls a lambda the function
    bound that takes a handle and calls the parameter with it (`klam`, on
    the copy of the stream), gives a lambda that makes the
    call to a function that runs it (`inner`), gives a lambda that makes the
    call to a function that hands it to a function it is given, which runs
    it (`handed`; on a copy of the stream the lambda names the function
    that changes instead of calling the parameter, `named`). `hold` is
    where the holder is named: by the caller, for a function parameter the
    closure is given to (`given`), or in the function itself, which gives it
    the closure (`inside`). `arg` is the handle the
    parameter is called with: the global (`global`), a handle parameter of
    the function (`param`), a `val` in the function that is a second name
    of either (`second`). `up` is who names the functions: the call of the
    function names both (`main`); a function in between is given the one
    that changes (`q_up`), the one that holds (`r_up`), both (`both_up`) or
    the handle (`handle_up`) and hands it on. `ck` is the function that
    changes: by itself (`own`), or through a function it gives by name
    (`hands`); on the copy of the stream, a lambda written where the
    function would be named does what it does (`qlam`).

    Near misses: the handle is another object than the global (`other`),
    the function only reads (`read`) or changes a number (`inplace`), the
    function that holds reads its view before it runs what it is given
    (`before`) or holds no view (`plain`); on the copy of the stream, a
    closure that names the function and is handed on under a holder named
    in the function goes to a function that only keeps it, and runs when
    the holder has returned (`kept`). Every break is rejected and reads
    freed memory when built without the checker; every near miss is
    accepted and runs clean, but for the ones with another object that the
    end of this function lists, which are rejected and run clean."""
    g.family = 'elemwrite'
    src = g.pick('list', 'list', 'text', 'nested')
    reach = g.pick('direct', 'direct', 'nested', 'bound', 'helper', 'copy', 'inner', 'handed')
    hold = g.pick('given', 'given', 'inside')
    arg = g.pick('global', 'param', 'second')
    up = g.pick('main', 'main', 'q_up', 'r_up', 'both_up', 'handle_up')
    ck = g.pick('own', 'own', 'hands')
    near = g.pick(None, None, None, None, None, 'other', 'read', 'inplace', 'before', 'plain')
    second_of = g.pick('global', 'param')
    # what the shapes allow
    takes_handle = arg == 'param' or (arg == 'second' and second_of == 'param')
    if near == 'other' and not takes_handle:
        arg = 'param'
        takes_handle = True
    if up == 'handle_up' and not takes_handle:
        up = 'main'
    if hold == 'inside' and up in ('r_up', 'both_up'):
        up = 'q_up'
    side = random.Random()
    side.setstate(g.rng.getstate())
    named = reach == 'handed' and side.choice((False, True))
    kept = named and hold == 'inside' and near is None and side.random() < 0.5
    if kept:
        near = 'kept'
    # (Later draws of the copy: the programs drawn before them stay.)
    klam = reach == 'direct' and side.random() < 0.3
    if klam:
        reach = 'klam'
    qlam = not named and up in ('main', 'r_up', 'handle_up') and side.random() < 0.3
    g.tag('viewclosure', src, reach, hold, arg, up, ck, near or 'breaks',
          second_of if arg == 'second' else 'plain', 'named' if named else 'param',
          'qlam' if qlam else 'qname')

    take, read, change = {
        'list': ('self.items.view()', 'println(v[0].upper())',
                 'for k in range(64) {\n            self.items.push(vcname(k))\n        }'),
        'text': ('self.title.bytes()', 'println("{v[0]}")', 'self.title = vcname(4)'),
        'nested': ('self.inner.rows.view()', 'println(v[0].upper())', 'self.inner = VCInner(5)'),
    }[src]
    ht = 'shared VCBook'
    ft = 'func() -> Void'
    rt = f'func({ft}) -> Void'
    qt = f'func({ht}) -> Void'
    order = [read, 'f()'] if near == 'before' else ['f()', read]
    top(g, 'func vcname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    top(g, 'object VCInner {\n    var rows: [String]\n    init(i: Int) {\n'
           '        self.rows = [vcname(i), vcname(i + 1)]\n    }\n}')
    top(g, 'object VCBook {\n    var items: [String]\n    var title: String\n'
           '    var inner: VCInner\n    var count: Int\n    init() {\n'
           '        self.items = [vcname(30), vcname(31)]\n        self.title = vcname(3)\n'
           '        self.inner = VCInner(1)\n        self.count = 0\n    }\n'
           f'    func change() {{\n        {change}\n    }}\n'
           '    func bump() {\n        self.count += 1\n    }\n'
           '    func peek() {\n        println("{self.items.len()} {self.count}")\n    }\n'
           f'    func flush(f: {ft}) {{\n        val v = {take}\n'
           + ''.join('        ' + x + '\n' for x in order) + '    }\n}')
    top(g, f'val vcg: {ht} = shared VCBook()')
    # the function that holds, and the function that changes
    if near == 'plain':
        top(g, f'func vchold(f: {ft}) {{\n    f()\n    vcg.peek()\n}}')
    else:
        top(g, f'func vchold(f: {ft}) {{\n    vcg.flush(f)\n}}')
    act = {'read': 'o.peek()', 'inplace': 'o.bump()'}.get(near, 'o.change()')
    if ck == 'hands' or reach == 'helper':
        top(g, f'func vcap1(q: {qt}, x: {ht}) {{\n    q(x)\n}}')
    if ck == 'hands':
        top(g, f'func vcact(o: {ht}) {{\n    {act}\n}}')
        top(g, f'func vcw(o: {ht}) {{\n    vcap1(vcact, o)\n}}')
    else:
        top(g, f'func vcw(o: {ht}) {{\n    {act}\n}}')
    if reach in ('inner', 'handed'):
        top(g, f'func vcrun(f: {ft}) {{\n    f()\n}}')
    if reach == 'handed':
        top(g, f'func vct1(r: {rt}, f: {ft}) {{\n    r(f)\n}}')
    if kept:
        top(g, f'var vckept: [{ft}] = []')
        top(g, f'func vckeep(f: {ft}) {{\n    vckept.push(f)\n}}')
        top(g, 'func vcrunkept() {\n    val n = vckept.len()\n    for i in range(n) {\n'
               '        val k = vckept[i]\n        k()\n    }\n}')

    # the function that gives the closure
    lines = []
    a = 'vcg'
    if arg == 'param':
        a = 'o'
    elif arg == 'second':
        lines.append('val l = ' + ('o' if second_of == 'param' else 'vcg'))
        a = 'l'
    to = 'r' if hold == 'given' else 'vchold'
    if reach == 'direct':
        lines += [f'{to}(func() {{', f'    q({a})', '})']
    elif reach == 'klam':
        lines += [f'val k = func(h: {ht}) {{', '    q(h)', '}', f'{to}(func() {{', f'    k({a})',
                  '})']
    elif reach == 'nested':
        lines += [f'{to}(func() {{', '    val k = func() {', f'        q({a})', '    }', '    k()',
                  '})']
    elif reach == 'bound':
        lines += ['val f = func() {', f'    q({a})', '}', f'{to}(f)']
    elif reach == 'helper':
        lines += [f'{to}(func() {{', f'    vcap1(q, {a})', '})']
    elif reach == 'copy':
        lines += ['val q2 = q', f'{to}(func() {{', f'    q2({a})', '})']
    elif reach == 'inner':
        lines += [f'{to}(func() {{', '    vcrun(func() {', f'        q({a})', '    })', '})']
    else:
        lines += [f'{to}(func() {{', f'    vct1({"vckeep" if kept else "vcrun"}, func() {{',
                  f'        {"vcw" if named else "q"}({a})', '    })', '})']
    extra = f', o: {ht}' if takes_handle else ''
    first = f'r: {rt}, ' if hold == 'given' else ''
    top(g, f'func vctop({first}q: {qt}{extra}) {{\n    ' + '\n    '.join(lines) + '\n}')

    b = Body()
    h = 'vcg'
    if near == 'other':
        b.line('val vcb = shared VCBook()')
        h = 'vcb'
    hand = ', o' if takes_handle else ''
    give = f', {h}' if takes_handle else ''
    hname = 'vchold, ' if hold == 'given' else ''
    # what is named for the function that changes: the function, or a
    # lambda written there that does what it does
    w = 'vcw'
    if qlam:
        w = f'func(p: {ht}) {{ ' + ('vcap1(vcact, p)' if ck == 'hands' else act.replace('o.', 'p.')) + ' }'
    if up == 'q_up':
        top(g, f'func vcout(q: {qt}{extra}) {{\n    vctop({hname}q{hand})\n}}')
        b.line(f'vcout(vcw{give})')
    elif up == 'r_up':
        top(g, f'func vcout(r: {rt}{extra}) {{\n    vctop(r, {w}{hand})\n}}')
        b.line(f'vcout(vchold{give})')
    elif up == 'both_up':
        top(g, f'func vcout(r: {rt}, q: {qt}{extra}) {{\n    vctop(r, q{hand})\n}}')
        b.line(f'vcout(vchold, vcw{give})')
    elif up == 'handle_up':
        top(g, f'func vcout(o: {ht}) {{\n    vctop({hname}{w}, o)\n}}')
        b.line(f'vcout({h})')
    else:
        b.line(f'vctop({hname}{w}{give})')
    if kept:
        b.line('vcrunkept()')
    b.line('println("done")')

    # Near misses with another object that a "may" rule rejects and that
    # run clean (`g.stale_only`). What a function changes behind a handle
    # it is given is taken to be some object of the type when the function
    # is not seen where the holder is named (#2646): the function that
    # changes is a parameter there (`q_up` with the holder given), it
    # changes through a function it gives by name and the handle comes
    # from a function in between (`handle_up` with `hands`), or the holder
    # is named in the function itself and the change is made through a
    # function that is given the handle (`hands`, `helper`). A closure
    # that names the function that changes and is handed on under a holder
    # the caller names is read exactly. A function that changes through a
    # function it gives by name states that change a second time as one
    # behind some handle of the type, and since #2909 that statement is
    # compared with the view of a holder the caller names as it is with
    # one named in the function (`hands` under either).
    # A lambda written for the function that changes is read with the
    # places it is run with where the function that gives it is called
    # (#2677); a lambda parameter that stands for the parameter of another
    # lambda, or that a function in between hands on with a function that
    # changes through a function it gives, stands for no place: the same
    # "may" rule answers.
    coarse = near == 'other' and (
        (hold == 'given' and
         (ck == 'hands' or
          (not named and (up == 'q_up' or (up == 'handle_up' and klam and not qlam) or
                          (up == 'r_up' and qlam and klam))))) or
        (hold == 'inside' and (ck == 'hands' or (reach == 'helper' and not qlam) or
                               (klam and qlam))))
    g.safe = near is not None and not coarse
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = coarse
    return b


def area_viewunnamed(g):
    """A view that a function holds while it runs a function it is given,
    where the change comes by a route that names no place for the caller
    (#2909, #2910, #2911): the matrix of those routes.

    `fam` is the route. `handle`: a closure that is given to a holder
    reaches the object through a handle without a name, read out of a
    field (`field`), a field behind a handle in a field (`deep`), the result
    of a call (`call`) or a field of a wrapper behind a handle (`wrap`); `who` makes the change there: a function the
    closure names (`named`), a function parameter the caller names a
    function for (`param`) or writes a lambda for (`qlam`), or a function
    that is called with another object and reaches the handle by itself
    (`inner`). `lam`: the closure gives a lambda to a helper that calls it
    with a handle, and the lambda calls a function parameter with that
    handle, written in place (`literal`) or bound to a `val` first
    (`bound`); or the function that changes does so through a lambda it
    gives to a helper, written by the caller (`qlam2`) or in a function
    with a name (`fnlam`). `kept`: a function that holds a view behind its
    handle while it calls the function it is given with a handle is kept in
    a list (`list`), a `var` (`var`), a global list (`global`) or a field
    behind a handle (`sfield`) and called out of it; the holder takes the handle (`hcy`), holds behind a global
    (`hcg`) or runs a closure that makes the call (`hh`). `local`: a view
    of a local that a closure of the function captured, held while a
    function the function was given runs, which runs the closure out of
    the place it was kept in; the parameter is called (`plain`), handed to
    a function that runs it (`handed`), called in a lambda given to one
    (`inlam`), or the view is given to a function that holds it while it
    runs the parameter (`lend`). `boxed`: the holder, which the caller names,
    reads the handle out of what it is given, an object (`object`), an object
    behind a handle (`shared`), a list (`list`), an enum value (`enum`), an
    interface value (`iface`), or takes it from the result of a call
    (`passed`), holds a view behind it and calls what it is given with it;
    or takes a handle that has no name where it is given (`beside`).
    `gives` is a lambda that changes behind its parameter (`lam`), one that
    does so through a helper (`help`), one that calls a function parameter
    with it (`param`), one that changes the same object through the global
    (`glob`), or one that calls a function parameter without an argument,
    named by the caller, that does (`thunk`); `route` is a function that calls the holder
    (`top`) or one that hands it on to that (`mid`). `hold` (of `handle` and `lam`) is where the holder is named:
    by the caller (`given`) or in the function (`inside`). `src` is what
    the view is of: a list (`list`) or the bytes of a String (`text`).

    Near misses: the function only reads (`read`) or changes a number
    (`inplace`), the holder reads its view before it runs what it is given
    (`before`) or holds no view (`plain`); for `lam`, another object than
    the one the holder has a view of (`other`); for `local`, no closure
    captured the local (`nokeep`), the view is taken after the run
    (`after`), the function given runs nothing (`nop`). Every break is
    rejected and reads freed memory when built without the rule; every
    near miss is accepted and runs clean, but for the ones the end of this
    function lists, which are rejected and run clean."""
    g.family = 'elemwrite'
    fam = g.pick('handle', 'handle', 'lam', 'kept', 'local', 'boxed', 'boxed')
    src = g.pick('list', 'list', 'text')
    hold = g.pick('given', 'given', 'inside')
    via = g.pick('field', 'call', 'wrap', 'deep')
    who = g.pick('named', 'param', 'qlam', 'inner')
    form = g.pick('literal', 'bound', 'qlam2', 'fnlam')
    store = g.pick('list', 'var', 'global', 'sfield')
    holder = g.pick('hcy', 'hcy', 'hcg', 'hh')
    shape = g.pick('plain', 'handed', 'inlam', 'lend')
    box = g.pick('object', 'shared', 'list', 'enum', 'iface', 'passed', 'beside', 'beside')
    gives = g.pick('lam', 'help', 'param', 'glob', 'thunk')
    route = g.pick('top', 'mid')
    near = g.pick(None, None, None, None, None, 'read', 'inplace', 'before', 'plain', 'other')
    lnear = g.pick(None, None, None, 'nokeep', 'after', 'nop')
    if fam == 'local':
        # a closure may not change a list it captured (E0328)
        near, src = lnear, 'text'
        if shape == 'lend' and near == 'after':
            near = 'nokeep'
    elif near == 'other' and fam != 'lam':
        near = None
    if fam == 'handle' and via == 'wrap' and who == 'inner':
        who = 'param'
    sub = {'handle': (via, who, hold), 'lam': (form, hold, 'none'),
           'kept': (store, holder, 'none'), 'local': (shape, 'none', 'none'),
           'boxed': (box, gives, route)}[fam]
    g.tag('viewunnamed', fam, src, *sub, near or 'breaks')

    ft = 'func() -> Void'
    top(g, 'func vuname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    coarse = False
    b = Body()
    if fam == 'local':
        top(g, f'var vugf: {ft} = func() {{ }}')
        top(g, f'func vukeep(f: {ft}) {{\n    vugf = f\n}}')
        top(g, 'func vucall0() {\n    val f = vugf\n    f()\n}')
        top(g, 'func vunop() {\n    println("nop")\n}')
        if shape in ('handed', 'inlam'):
            top(g, f'func vurun(f: {ft}) {{\n    f()\n}}')
        if shape == 'lend':
            top(g, f'func vuinner(f: {ft}, b: View[UInt8]) {{\n    f()\n'
                   '    println("{b[0]}")\n}')
        take, read, change = 's.bytes()', 'println("{v[0]}")', 's = vuname(2)'
        init = 'vuname(1)'
        run = {'plain': 'f()', 'handed': 'vurun(f)', 'lend': f'vuinner(f, {take})',
               'inlam': 'vurun(func() {\n        f()\n    })'}[shape]
        lines = [f'var s = {init}']
        if near != 'nokeep':
            lines.append('vukeep(func() {\n        ' + change + '\n    })')
        if shape == 'lend':
            lines.append(run)
        elif near == 'after':
            lines += [run, f'val v = {take}', read]
        else:
            lines += [f'val v = {take}', run, read]
        if near == 'nokeep':
            lines.append(change.replace('\n        ', '\n    '))
            lines.append('println("{s.len()}")')
        top(g, f'func vugo(f: {ft}) {{\n    ' + '\n    '.join(lines) + '\n}')
        b.line('vugo(vunop)' if near == 'nop' else 'vugo(vucall0)')
        b.line('println("done")')
        # The function is rejected for what it may be given: a caller that
        # gives one that runs nothing is rejected with it.
        coarse = near == 'nop'
        g.safe = near is not None and not coarse
        g.must = False
        g.expect = 'safe' if g.safe else 'checker'
        g.view_loop = False
        g.loop_stops = False
        g.stale_only = coarse
        return b

    take, read, change = {
        'list': ('self.items.view()', 'println(v[0].upper())',
                 'for k in range(64) {\n            self.items.push(vuname(k))\n        }'),
        'text': ('self.title.bytes()', 'println("{v[0]}")', 'self.title = vuname(4)'),
    }[src]
    ht = 'shared VUShop'
    rt = f'func({ft}) -> Void'
    qt = f'func({ht}) -> Void'
    order_f = [read, 'f()'] if near == 'before' else ['f()', read]
    order_q = [read, 'q(o)'] if near == 'before' else ['q(o)', read]
    top(g, 'object VUShop {\n    var items: [String]\n    var title: String\n'
           '    var count: Int\n    init() {\n'
           '        self.items = [vuname(30), vuname(31)]\n        self.title = vuname(3)\n'
           '        self.count = 0\n    }\n'
           f'    func change() {{\n        {change}\n    }}\n'
           '    func bump() {\n        self.count += 1\n    }\n'
           '    func peek() {\n        println("{self.items.len()} {self.count}")\n    }\n'
           + (f'    func h0(f: {ft}) {{\n        f()\n        self.peek()\n    }}\n'
              f'    func hc(q: {qt}, o: {ht}) {{\n        q(o)\n        self.peek()\n    }}\n'
              if near == 'plain' else
              f'    func h0(f: {ft}) {{\n        val v = {take}\n'
              + ''.join('        ' + x + '\n' for x in order_f) + '    }\n'
              f'    func hc(q: {qt}, o: {ht}) {{\n        val v = {take}\n'
              + ''.join('        ' + x + '\n' for x in order_q) + '    }\n')
           + '}')
    top(g, f'val vug: {ht} = shared VUShop()')
    act = {'read': 'peek()', 'inplace': 'bump()'}.get(near, 'change()')
    top(g, f'func vuw(o: {ht}) {{\n    o.{act}\n}}')
    wlam = f'func(p: {ht}) {{ p.{act} }}'

    if fam == 'kept':
        if holder == 'hcy':
            top(g, f'func vuh(x: {ht}, q: {qt}) {{\n    x.hc(q, x)\n}}')
            sig, call = f'func({ht}, {qt}) -> Void', '(vub, vuw)'
            b.line('val vub = shared VUShop()')
        elif holder == 'hcg':
            top(g, f'func vuh(q: {qt}) {{\n    vug.hc(q, vug)\n}}')
            sig, call = f'func({qt}) -> Void', '(vuw)'
        else:
            top(g, f'func vuh(x: {ht}, y: {ht}, q: {qt}) {{\n'
                   '    x.h0(func() {\n        q(y)\n    })\n}')
            sig, call = f'func({ht}, {ht}, {qt}) -> Void', '(vub, vub, vuw)'
            b.line('val vub = shared VUShop()')
        if store == 'list':
            b.line('val l = [vuh]')
            b.line(f'l[0]{call}')
        elif store == 'var':
            b.line('var l = vuh')
            b.line(f'l{call}')
            b.line('l = vuh')
        elif store == 'sfield':
            top(g, f'object VUKeep {{\n    var f: {sig}\n    init(f: {sig}) {{\n'
                   '        self.f = f\n    }\n}')
            b.line('val k = shared VUKeep(vuh)')
            b.line(f'k.f{call}')
        else:
            top(g, f'var vuhs: [{sig}] = []')
            b.line('vuhs.push(vuh)')
            b.line('val k = vuhs[0]')
            b.line(f'k{call}')
        b.line('println("done")')
        # A holder with such a clash is not kept, whatever it is given
        # where it is called (the decision on #2666).
        coarse = near in ('read', 'inplace')
    elif fam == 'boxed':
        if box in ('object', 'shared'):
            top(g, f'object VUDesk {{\n    val shop: {ht}\n    init(s: {ht}) {{\n'
                   '        self.shop = s\n    }\n}')
        if box == 'enum':
            top(g, f'enum VUPick {{\n    One({ht}),\n    Nil\n}}')
        if box == 'iface':
            top(g, f'interface VUHas {{\n    readonly func shop() -> {ht}\n}}')
            top(g, f'object VUDeskI impl VUHas {{\n    val s: {ht}\n'
                   f'    readonly func shop() -> {ht} {{\n        return self.s\n    }}\n}}')
        if box == 'passed':
            top(g, f'func vupass(o: {ht}) -> {ht} {{\n    return o\n}}')
        bt, made, h = {'object': ('VUDesk', 'VUDesk(vug)', 'x.shop'),
                       'shared': ('shared VUDesk', 'shared VUDesk(vug)', 'x.shop'),
                       'list': (f'[{ht}]', '[vug]', 'x[0]'),
                       'enum': ('VUPick', 'VUPick.One(vug)', 'h'),
                       'iface': ('VUHas', 'VUDeskI(vug)', 'x.shop()'),
                       'passed': (ht, 'vug', 'vupass(x)'),
                       'beside': (ht, 'vug', 'x')}[box]
        gx = 'x'
        if box == 'beside':
            top(g, f'func vuget() -> {ht} {{\n    return vug\n}}')
            gx = 'vuget()'
        body = f'    {h}.hc(q, {h})'
        if box == 'enum':
            body = ('    match x {\n        VUPick.One(h) -> {\n        ' + body
                    + '\n        }\n        VUPick.Nil -> { }\n    }')
        top(g, f'func vuh(x: {bt}, q: {qt}) {{\n{body}\n}}')
        rt = f'func({bt}, {qt}) -> Void'
        extra, more, on = '', '', ''
        if gives == 'lam':
            lam = f'func(k: {ht}) {{ k.{act} }}'
        elif gives == 'help':
            top(g, f'func vuap1(q: {qt}, x: {ht}) {{\n    q(x)\n}}')
            lam = f'func(k: {ht}) {{ vuap1(vuw, k) }}'
        elif gives == 'glob':
            lam = f'func(k: {ht}) {{ vug.{act} }}'
        elif gives == 'thunk':
            top(g, f'func vug0() {{\n    vug.{act}\n}}')
            lam, extra, more, on = f'func(k: {ht}) {{ p() }}', f', p: {ft}', ', vug0', ', p'
        else:
            lam, extra, more, on = f'func(k: {ht}) {{ p(k) }}', f', p: {qt}', ', vuw', ', p'
        top(g, f'func vutop(r: {rt}, x: {bt}{extra}) {{\n    r({gx}, {lam})\n}}')
        if route == 'mid':
            top(g, f'func vumid(r: {rt}, x: {bt}{extra}) {{\n    vutop(r, x{on})\n}}')
        b.line(f'vu{route}(vuh, {made}{more})')
        b.line('println("done")')
    else:
        if near == 'plain':
            top(g, f'func vuhold(f: {ft}) {{\n    f()\n    vug.peek()\n}}')
        else:
            top(g, f'func vuhold(f: {ft}) {{\n    vug.h0(f)\n}}')
        to = 'r' if hold == 'given' else 'vuhold'
        first = f'r: {rt}, ' if hold == 'given' else ''
        hname = 'vuhold, ' if hold == 'given' else ''
        if fam == 'handle':
            if via in ('field', 'deep'):
                top(g, f'object VUDesk {{\n    val shop: {ht}\n    init(s: {ht}) {{\n'
                       '        self.shop = s\n    }\n}')
            if via == 'field':
                b.line('val d = VUDesk(vug)')
                h, extra, give, t = 'd.shop', 'd: VUDesk', 'd', ht
            elif via == 'deep':
                top(g, f'object VUDeep {{\n    val desk: shared VUDesk\n    init(s: {ht}) {{\n'
                       '        self.desk = shared VUDesk(s)\n    }\n}')
                b.line('val d = shared VUDeep(vug)')
                h, extra, give, t = 'd.desk.shop', 'd: shared VUDeep', 'd', ht
            elif via == 'call':
                top(g, f'func vuget() -> {ht} {{\n    return vug\n}}')
                h, extra, give, t = 'vuget()', '', '', ht
            else:
                top(g, f'object VUWrap {{\n    var inner: {ht}\n    init() {{\n'
                       '        self.inner = vug\n    }\n}')
                top(g, f'func vuw2(x: shared VUWrap) {{\n    x.inner.{act}\n}}')
                b.line('val n = shared VUWrap()')
                h, extra, give, t = 'n', 'n: shared VUWrap', 'n', 'shared VUWrap'
            wn = 'vuw2' if via == 'wrap' else 'vuw'
            wl = f'func(p: shared VUWrap) {{ p.inner.{act} }}' if via == 'wrap' else wlam
            if who == 'named':
                params, args = [extra], [give]
                body = f'{wn}({h})'
            elif who == 'inner':
                top(g, f'func vuw3(o: {ht}) {{\n    vuw({h if via == "call" else "o"})\n}}')
                if via in ('field', 'deep'):
                    # the function reaches the handle through a global desk
                    top(g, 'val vud: VUDesk = VUDesk(vug)')
                    top(g, f'func vuw4(o: {ht}) {{\n    vuw(vud.shop)\n}}')
                b.line('val vub = shared VUShop()')
                params, args = [f'q: {qt}', f'o: {ht}'], ['vuw4' if via in ('field', 'deep') else 'vuw3', 'vub']
                body = 'q(o)'
            else:
                params, args = [f'q: func({t}) -> Void', extra], [wn if who == 'param' else wl, give]
                body = f'q({h})'
            params = [p for p in params if p]
            args = [a for a in args if a]
            top(g, f'func vutop({first}{", ".join(params)}) {{\n    {to}(func() {{\n'
                   f'        {body}\n    }})\n}}')
            b.line(f'vutop({hname}{", ".join(args)})'.replace(', )', ')'))
        else:
            top(g, f'func vuap1(q: {qt}, x: {ht}) {{\n    q(x)\n}}')
            target = 'vug'
            if near == 'other':
                b.line('val vub = shared VUShop()')
                target = 'vub'
            if form == 'literal':
                top(g, f'func vutop({first}q: {qt}, o: {ht}) {{\n    {to}(func() {{\n'
                       f'        vuap1(func(h: {ht}) {{\n            q(h)\n        }}, o)\n    }})\n}}')
                b.line(f'vutop({hname}vuw, {target})')
            elif form == 'bound':
                top(g, f'func vutop({first}q: {qt}, o: {ht}) {{\n'
                       f'    val k = func(h: {ht}) {{\n        q(h)\n    }}\n'
                       f'    {to}(func() {{\n        vuap1(k, o)\n    }})\n}}')
                b.line(f'vutop({hname}vuw, {target})')
            else:
                top(g, f'func vutop({first}q: {qt}, o: {ht}) {{\n    {to}(func() {{\n'
                       '        q(o)\n    })\n}')
                inner = f'vuap1(func(k: {ht}) {{ k.{act} }}, o)'
                if form == 'qlam2':
                    b.line(f'vutop({hname}func(o: {ht}) {{ {inner} }}, {target})')
                else:
                    top(g, f'func vuwl(o: {ht}) {{\n    {inner}\n}}')
                    b.line(f'vutop({hname}vuwl, {target})')
            # What a lambda changes behind its parameter is behind some
            # object of the type for the callers of the function with a
            # name that gives it (#2646), and so is what a function
            # parameter changes that is given the handle under a holder
            # named in the function (area_viewclosure); the other forms,
            # and a lambda the caller writes, are read with the place the
            # helper calls the lambda with.
            coarse = near == 'other' and (
                form == 'fnlam' or (hold == 'inside' and form in ('literal', 'bound')))
        b.line('println("done")')
    g.safe = near is not None and not coarse
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = coarse
    return b


def area_elemunpinned(g):
    """A loop over an array of fixed size or a bounded vector, whose
    elements a route the rule of #1538 does not read releases without
    naming one (#2288). Such a loop has no pin: the vector emptied, or a
    place around it replaced, was read after it was freed until the copy
    the loop reads owned what it copied (#2136, `g.kept`).

    `where` is what the loop is over: `bv` (a global bounded vector), `gbv`
    and `garr` (a bounded vector, an array of fixed size, in a global
    object), `lbv` and `larr` (the same in an element of a global list).
    `change`, by a method called through an interface (`iface`), a function
    the loop calls that makes that call (`callee`) or a function value read
    out of a field (`fnfield`): `clear`, `pop`, `remove` (of the vector),
    `assign` (the vector, or the object or the list around it, is given
    another value), `outer_clear`, `outer_pop` (the list on the way loses
    the element), `outer_elem` (that element is replaced).

    `g.expect` as in area_elemwrite. Near misses, which are exact: `push`
    and `insert` (the vector is added to: nothing in it is released),
    `outer_push` (the list on the way grows), `after`, `leave` (the variable
    is read, then the change, then `break`). `late` is no near miss: the
    variable is read before the change only, and the next round reads its
    element as the loop copied it when it started."""
    g.family = 'elemwrite'
    where = g.pick('bv', 'bv', 'gbv', 'garr', 'lbv', 'larr')
    route = g.pick('iface', 'iface', 'callee', 'fnfield')
    bounded = where in ('bv', 'gbv', 'lbv')
    in_list = where in ('lbv', 'larr')
    changes = ['assign']
    if bounded:
        changes += ['clear', 'clear', 'pop', 'remove']
    if in_list:
        changes += ['outer_clear', 'outer_pop', 'outer_elem']
    change = g.pick(*changes)
    nears = [None, None, None, None, 'after', 'leave']
    # a function value may change anything a reference reaches
    if bounded and route != 'fnfield':
        nears += ['push', 'push', 'insert']
    if in_list and route != 'fnfield':
        nears += ['outer_push', 'outer_push']
    near = g.pick(*nears)
    # the variable is read before the change only: the next round reads
    # its element as the loop copied it
    late = near is None and g.pick(False, False, True)

    g.tops.append('func euname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    g.tops.append('object EUBox {\n    var arr: [String; 2]\n    var bv: [String; <=4]\n'
                  '    init(i: Int) {\n        self.arr = [euname(i), euname(i + 1)]\n'
                  '        self.bv = [euname(i + 2), euname(i + 3)]\n    }\n}')
    g.tops.append('var eubv: [String; <=4] = [euname(1), euname(2)]\n'
                  'var eubox: EUBox = EUBox(1)\nvar euboxes: [EUBox] = [EUBox(1), EUBox(5)]')
    outer = {'bv': 'eubv', 'gbv': 'eubox.bv', 'garr': 'eubox.arr',
             'lbv': 'euboxes[0].bv', 'larr': 'euboxes[0].arr'}[where]
    if near == 'push':
        work = f'if {outer}.len() < 4 {{\n    {outer}.push(euname(9))\n}}'
    elif near == 'insert':
        work = f'if {outer}.len() < 4 {{\n    {outer}.insert(0, euname(9))\n}}'
    elif near == 'outer_push':
        work = 'euboxes.push(EUBox(9))'
    elif change == 'clear':
        work = f'{outer}.clear()'
    elif change == 'pop':
        work = f'if {outer}.len() > 0 {{\n    val gone = {outer}.pop()\n}}'
    elif change == 'remove':
        # the first element, which the round has read; `late`, the last
        # one, which a later round reads (an index is not compared)
        at = f'{outer}.len() - 1' if late else '0'
        work = f'if {outer}.len() > 0 {{\n    {outer}.remove({at})\n}}'
    elif change == 'outer_clear':
        work = 'euboxes.clear()'
    elif change == 'outer_pop':
        work = 'while euboxes.len() > 0 {\n    val gone = euboxes.pop()\n}'
    elif change == 'outer_elem':
        work = 'euboxes[0] = EUBox(7)'
    elif where == 'bv':
        work = 'eubv = [euname(7)]'
    elif where in ('gbv', 'garr'):
        work = g.pick('eubox = EUBox(7)',
                      'eubox.bv = [euname(7)]' if where == 'gbv'
                      else 'eubox.arr = [euname(7), euname(8)]')
    else:
        work = 'euboxes = [EUBox(7)]'
    b = Body()
    if route == 'fnfield':
        g.tops.append('func euwork() {\n    ' + ind(work) + '\n}')
        g.tops.append('object EUHook {\n    var f: func() -> Void\n'
                      '    init(f: func() -> Void) {\n        self.f = f\n    }\n}')
        b.line('val euh = EUHook(euwork)')
        stmts = ['euh.f()']
    else:
        g.tops.append('interface EUChange {\n    func go() -> Void\n}')
        g.tops.append('object EUDrain impl EUChange {\n    var k: Int\n    init() {\n'
                      '        self.k = 1\n    }\n    func go() -> Void {\n        '
                      + ind(work, 2) + '\n    }\n}')
        b.line('var euc: EUChange = EUDrain()')
        if route == 'callee':
            g.tops.append('func eurelay(var c: EUChange) {\n    c.go()\n}')
            stmts = ['eurelay(euc)']
        else:
            stmts = ['euc.go()']
    g.tag(where, route, change, near or ('late' if late else 'breaks'))
    b.open(f'for x in {outer}')
    if late or near == 'leave':
        b.line('println(x.upper())')
    if near != 'after':
        for x in stmts:
            b.line(x)
    if near == 'leave':
        b.line('break')
    elif not late:
        b.line('println(x.upper())')
    b.close()
    if near == 'after':
        for x in stmts:
            b.line(x)
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    # The copy the loop reads owns the strings it copied (#2136): a break
    # the checker rejects runs clean in a build without it.
    g.kept = True
    return b


def area_lentresult(g):
    """The result of a call that an element of a growable list was lent to,
    used where it is written (#2754). The address of the element lives for
    that call (manual 6.4), so a callee that hands it back, by itself or in
    the value it returns, gives the caller a stale pointer: E0376 with the
    checker where the result is used with no name, and in a default build
    the read stops at the pointer's check ("stale pointer dereference"), or
    at the pin of the list when the pointer was given on to a call that
    changes the list. Before #2754 only `f(g(xs[0]))` with `g` returning
    the pointer itself was reported, and only in a function with a binding;
    a default build that inlined a small callee kept no pin and no
    generation for the call, and read the element after the list moved.

    `chain`: one to three calls, each given the pointer the one before it
    handed back: `first` (the pointer), `mk` (an object with it), `mko` (an
    object in an object), `mkl` (a list), `mkg` (a generic box), each small
    enough to be inlined (`S`) or not (`L`); or `me`, a method of the
    element that returns its own address, as the first. `place`: a global
    list, a list in a global object, a list in a list, a local list.
    `use`: `reader` (given to a function that reads), `grower` (given to a
    function that grows the list, then reads), `field`, `interp`, `cond`,
    `returned` (by a function of its own), `literal`. `where`: the
    function has a binding of its own or has none (`alone`).

    Near misses, which are exact (accepted in every mode, a clean run):
    `other` (the first callee returns a pointer to a global, which the rest
    of the chain hands on), `number`, `plain_part` (a part of the result
    that holds no pointer), `statement`, `element` (the element itself is
    given to the reader)."""
    g.family = 'lentresult'
    g.tops.append('func lrname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    g.tops.append('object LRHolder {\n    var note: String\n    var n: Int\n'
                  '    init(i: Int) {\n        self.note = lrname(i + 10)\n        self.n = i\n    }\n'
                  '    func me() -> *LRHolder {\n        return self\n    }\n}')
    g.tops.append('object LRKeep {\n    val p: *LRHolder\n}\n'
                  'object LROuter {\n    val k: LRKeep\n}\n'
                  'object LRBox[T] {\n    val v: T\n}\n'
                  'object LRKeepN {\n    val p: *LRHolder\n    val n: Int\n}\n'
                  'object LRShelf {\n    var items: [LRHolder]\n    init() {\n'
                  '        self.items = [LRHolder(1), LRHolder(2)]\n    }\n}')
    g.tops.append('var lrxs: [LRHolder] = [LRHolder(1), LRHolder(2)]\n'
                  'var lrxss: [[LRHolder]] = [[LRHolder(1), LRHolder(2)], [LRHolder(3)]]\n'
                  'var lrg: LRShelf = LRShelf()\nvar lrbase: LRHolder = LRHolder(7)')
    g.tops.append('func lrpad(n0: Int) -> Int {\n    var n = n0\n    for i in range(3) {\n'
                  '        n += i\n    }\n    if n > 100 {\n        println("big")\n    }\n'
                  '    return n\n}')
    g.tops.append('func lrgrow() {\n    for i in range(40) {\n        lrxs.push(LRHolder(i))\n'
                  '        lrxss[0].push(LRHolder(i))\n        lrg.items.push(LRHolder(i))\n    }\n}')
    for size, pad in (('S', ''), ('L', '    lrpad(1)\n')):
        g.tops.append(f'func lrfirst{size}(p: *LRHolder) -> *LRHolder {{\n{pad}    return p\n}}\n'
                      f'func lrmk{size}(p: *LRHolder) -> LRKeep {{\n{pad}    return LRKeep(p)\n}}\n'
                      f'func lrmko{size}(p: *LRHolder) -> LROuter {{\n{pad}    return LROuter(LRKeep(p))\n}}\n'
                      f'func lrmkl{size}(p: *LRHolder) -> [*LRHolder] {{\n{pad}    return [p]\n}}\n'
                      f'func lrmkg{size}(p: *LRHolder) -> LRBox[*LRHolder] {{\n{pad}    return LRBox[*LRHolder](p)\n}}\n'
                      f'func lrother{size}(p: *LRHolder) -> *LRHolder {{\n{pad}    return lrbase\n}}\n'
                      f'func lrmkn{size}(p: *LRHolder) -> LRKeepN {{\n{pad}    return LRKeepN(p, 5)\n}}')
    g.tops.append('func lrcnt(p: *LRHolder) -> Int {\n    return p.n\n}\n'
                  'func lrquiet(p: *LRHolder) {\n    println(p.note.upper())\n}\n'
                  'func lruse(p: *LRHolder) {\n    lrgrow()\n    println(p.note.upper())\n}\n'
                  'func lrquietl(l: [*LRHolder]) {\n    println(l[0].note.upper())\n}')
    parts = {'first': '%s', 'mk': '%s.p', 'mko': '%s.k.p', 'mkl': '%s[0]', 'mkg': '%s.v'}
    place = g.pick('global', 'global', 'field', 'inner', 'local')
    elem = {'global': g.pick('lrxs[0]', 'lrxs[1]'), 'field': 'lrg.items[0]',
            'inner': 'lrxss[0][1]', 'local': 'lrls[0]'}[place]
    near = g.pick(None, None, None, None, None, 'other', 'number', 'plain_part', 'statement',
                  'element')
    where = g.pick('bound', 'alone') if place != 'local' else 'bound'
    uses = ['reader', 'field', 'interp', 'cond', 'literal']
    if place != 'local':
        uses += ['grower', 'grower', 'returned']
    use = g.pick(*uses)
    steps = []
    ptr = elem
    for i in range(g.pick(1, 1, 2, 3)):
        if i == 0 and near == 'other':
            ptr = 'lrother%s(%s)' % (g.pick('S', 'L'), ptr)
            steps.append('other')
        elif i == 0 and near is None and g.pick(False, False, False, True):
            ptr = '%s.me()' % ptr
            steps.append('me')
        else:
            c = g.pick(*sorted(parts))
            ptr = parts[c] % ('lr%s%s(%s)' % (c, g.pick('S', 'L'), ptr))
            steps.append(c)
    b = Body()
    if place == 'local':
        b.line('var lrls: [LRHolder] = [LRHolder(1), LRHolder(2)]')
        b.line('lrls.push(LRHolder(3))')
    elif where == 'bound':
        b.line('val lrz = 3')
        b.line('println("{lrz}")')
    if near == 'number':
        b.line(f'println("{{lrcnt({elem})}}")')
        steps = ['cnt']
    elif near == 'plain_part':
        b.line('println("{lrmkn%s(%s).n}")' % (g.pick('S', 'L'), elem))
        steps = ['mkn']
    elif near == 'statement':
        b.line('lrmk%s(%s)' % (g.pick('S', 'L'), elem))
        b.line('lrfirst%s(%s)' % (g.pick('S', 'L'), elem))
        steps = ['stmt']
    elif near == 'element':
        b.line(f'lrquiet({elem})')
        steps = ['elem']
    elif use == 'returned':
        head = '    val lrw = 4\n    println("{lrw}")\n' if where == 'bound' else ''
        g.tops.append('func lrret() -> *LRHolder {\n%s    return %s\n}' % (head, ptr))
        b.line('lrquiet(lrret())')
    else:
        b.line({'reader': 'lrquiet(%s)' % ptr,
                'grower': 'lruse(%s)' % ptr,
                'field': 'println(%s.note.upper())' % ptr,
                'interp': 'println("{%s.n}")' % ptr,
                'literal': 'lrquietl([%s])' % ptr}.get(use)
               or 'if %s.n > 0 {\n    println("positive")\n}' % ptr)
    b.line('println("done")')
    g.tag(place, where, use, near or 'stale', *steps)
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    return b


def area_vieworigin(g):
    """A view of a list in an object behind a `shared` handle, read after
    the list was changed behind a second handle to the object whose origin
    is not a `val` copy of the first (#2665).

    One `VOBook` is behind `base`: a `val` of the function (`local`) or a
    global (`global`). The second handle comes from it by `origin`: the
    result of a call given where it is used (`result`), a `val` bound to
    such a result (`bound`), the result of a generic function (`generic`),
    of a method of another book (`method`), a `var` that was assigned
    (`var`), a name bound by a tuple pattern (`tuple`), or the parameter of
    a lambda that is called by name (`lparam`). `side` is where the second
    handle is used: it is the one the view is held behind (`view`) or the
    one the change is made through (`chg`). `holder` is what holds the
    view while the lambda runs: a function that is given the handle
    (`func`), one that hands it on to that function (`deep`), or the method
    itself (`method`). `what` is the change: the list is added to (`push`)
    or replaced (`assign`).

    Every break is accepted by a default build and reads the buffer the
    list left (the test runs under valgrind, PF_BORROW_MEMCHECK), and is
    E0377 with the checker. Near misses (`g.safe`), which are exact and
    accepted in every mode: the change is of another list of the object
    (`other_field`), behind a handle of another type that comes by the same
    origin (`other_type`), an element given another value where it sits
    (`in_place`), or the lambda changes nothing (`reads`)."""
    g.family = 'elemwrite'
    origin = g.pick('result', 'bound', 'generic', 'method', 'var', 'tuple', 'lparam')
    side = g.pick('view', 'chg')
    holder = g.pick('func', 'func', 'deep', 'method')
    what = g.pick('push', 'push', 'assign')
    base = g.pick('local', 'local', 'global')
    near = g.pick(None, None, None, None, None, 'other_field', 'other_type', 'in_place', 'reads')
    g.tag('vieworigin', origin, side, holder, what, base, near or 'breaks')

    g.tops.append('func voname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    grow = {'push': 'for k in range(64) {\n            self.items.push(voname(k))\n        }',
            'assign': 'self.items = [voname(7)]'}[what]
    g.tops.append(
        'object VOBook {\n    var items: [String]\n    var notes: [String]\n'
        '    init() {\n        self.items = [voname(30), voname(31)]\n'
        '        self.notes = [voname(40)]\n    }\n'
        '    func flush(f: func() -> Void) {\n        val v = self.items.view()\n        f()\n'
        '        println(v[0].upper())\n    }\n'
        f'    func more() {{\n        {grow}\n    }}\n'
        '    func note() {\n        for k in range(64) {\n            self.notes.push(voname(k))\n'
        '        }\n    }\n'
        '    func set_first() {\n        self.items[0] = voname(9)\n    }\n'
        '    func me(b: shared VOBook) -> shared VOBook {\n        return b\n    }\n'
        '    func mes(s: shared VOShelf) -> shared VOShelf {\n        return s\n    }\n}')
    g.tops.append('object VOShelf {\n    var items: [String]\n'
                  '    init() {\n        self.items = [voname(50)]\n    }\n'
                  '    func more() {\n        for k in range(64) {\n'
                  '            self.items.push(voname(k))\n        }\n    }\n}')
    g.tops.append('func vohold(b: shared VOBook, f: func() -> Void) {\n    b.flush(f)\n}')
    g.tops.append('func vodeep(b: shared VOBook, f: func() -> Void) {\n    vohold(b, f)\n}')
    g.tops.append('func vosame(b: shared VOBook) -> shared VOBook {\n    return b\n}')
    g.tops.append('func vosames(s: shared VOShelf) -> shared VOShelf {\n    return s\n}')
    g.tops.append('func vopass[T](x: T) -> T {\n    return x\n}')
    g.tops.append('val vogb: shared VOBook = shared VOBook()')

    b = Body()
    if base == 'local':
        b.line('val vob = shared VOBook()')
        first = 'vob'
    else:
        first = 'vogb'
    b.line('val vos = shared VOShelf()')
    # the handle of another type takes the place of the second handle when
    # the near miss is `other_type` and the second handle makes the change
    shelf = near == 'other_type' and side == 'chg'
    src, ty, same, me = ('vos', 'VOShelf', 'vosames', 'mes') if shelf else \
        (first, 'VOBook', 'vosame', 'me')
    if origin == 'result':
        second = f'{same}({src})'
    elif origin == 'bound':
        b.line(f'val voc = {same}({src})')
        second = 'voc'
    elif origin == 'generic':
        second = f'vopass({src})'
    elif origin == 'method':
        b.line('val voo = shared VOBook()')
        second = f'voo.{me}({src})'
    elif origin == 'var':
        b.line(f'var voc = shared {ty}()')
        b.line(f'voc = {src}')
        second = 'voc'
    elif origin == 'tuple':
        b.line(f'val (voc, von) = ({src}, 1)')
        b.line('println("{von}")')
        second = 'voc'
    else:
        second = 'vox'
    recv, target = (second, first) if side == 'view' else (first, second)
    if near == 'other_type' and side == 'view':
        target = 'vos'
    method = {'other_field': 'note', 'in_place': 'set_first'}.get(near, 'more')
    change = 'println("nothing")' if near == 'reads' else f'{target}.{method}()'
    lam = f'func() {{\n    {change}\n}}'
    call = {'func': f'vohold({recv}, {lam})', 'deep': f'vodeep({recv}, {lam})',
            'method': f'{recv}.flush({lam})'}[holder]
    if origin == 'lparam':
        inner = '\n'.join('    ' + x for x in call.split('\n'))
        b.line(f'val vog = func(vox: shared {ty}) {{\n{inner}\n}}')
        b.line(f'vog({src})')
    else:
        b.line(call)
    b.line(f'println("{{{first}.items.len()}} {{{first}.notes.len()}} {{vos.items.len()}}")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = False
    return b


def area_viewrepoint(g):
    """A view written as an operand, of a list or a String in an object
    behind a `shared` handle, read after the place the handle was read out
    of was changed (#2674).

    A view retains nothing: the object lives while the place that holds
    its handle keeps it. `reach` is that place: a global (`global`), a
    field of a global object (`gfield`), an element of a global list
    (`gelem`), a field of an object behind a global handle (`ghandle`) or
    behind a local one (`lhandle`), a field behind two handles (`nested`),
    an element of a view parameter of a function that is given a view of
    the global list (`vparam`: the function cannot name the list).
    `change` is what ends the object: the place is given another handle
    (`assign`), a method of the object that holds it does that (`method`),
    the value around it is replaced (`whole`), the list that holds it is
    emptied (`clear`). `route` is how the change comes to run while the
    view is in use: a function given by name beside the view (`named`), a
    lambda written at the call (`lambda`) or bound to a `val` (`bound`),
    the function that is given the view calls it by name (`callee`), a
    later operand of the same call (`later`), a function that hands the
    view and the function on (`handed`). `view` is the view: of the list
    (`list`), a slice of it (`slice`), the bytes of a String (`bytes`), one
    a function makes of the view it is given (`made`).

    Every break is accepted by a default build and is E0377 with the
    checker. The compiled code keeps the handle the view was read through
    for the operation (#2982), so the run is clean under valgrind
    (PF_BORROW_MEMCHECK) where it read the memory the object left
    (`g.kept`). Near misses (`g.safe`), which are exact and
    accepted in every mode: another place is changed (`other`), the view
    is taken through a `val` that copies the handle (`valcopy`), a method called
    through the handle holds the view of its own list (`receiver`), the
    change is made after the call (`after`), the function changes nothing
    (`nop`)."""
    g.family = 'elemwrite'
    reach = g.pick('global', 'gfield', 'gelem', 'ghandle', 'lhandle', 'nested', 'vparam')
    route = g.pick('named', 'named', 'lambda', 'bound', 'callee', 'later', 'handed')
    view = g.pick('list', 'list', 'slice', 'bytes', 'made')
    near = g.pick(None, None, None, None, None, None, 'other', 'valcopy', 'receiver',
                  'after', 'nop')
    change = g.pick(*{'global': ('assign',), 'gfield': ('assign', 'whole'),
                      'gelem': ('assign', 'clear'), 'ghandle': ('assign', 'method'),
                      'lhandle': ('method',), 'nested': ('assign', 'whole'),
                      'vparam': ('assign', 'clear')}[reach])
    if reach == 'lhandle' and route in ('named', 'callee', 'later'):
        # the local is reached by a lambda of `main` alone
        route = 'lambda'
    if reach == 'vparam':
        # the function that takes the view lends "some place" while the
        # function it is given runs: one that changes any place others can
        # reach is rejected, so the near misses are those that change none
        if route in ('callee', 'later', 'handed'):
            route = 'named'
        if near in ('other', 'valcopy', 'receiver'):
            near = 'nop'
    if near == 'receiver':
        view = 'list'
        if route in ('callee', 'later', 'handed'):
            route = 'named' if reach != 'lhandle' else 'lambda'
    if near in ('after', 'nop') and route in ('callee', 'later'):
        route = 'named' if reach != 'lhandle' else 'lambda'
    if near == 'receiver' and reach == 'gelem':
        # an element is no place that keeps its receiver: the list that is
        # emptied ends the object under the method (rejected before #2674)
        near = 'other'
    if near in ('other', 'nop') and route == 'bound' and reach not in ('lhandle', 'vparam'):
        # a lambda bound to a `val` is a function value to the callee, and
        # one may reach any global: rejected whatever it does, as for the
        # handle itself
        route = 'lambda'
    g.tag('viewrepoint', reach, change, route, view, near or 'breaks')

    vt = 'View[UInt8]' if view == 'bytes' else 'View[String]'
    read = 'println("{v[3]}")' if view == 'bytes' else 'println(v[1].upper())'
    g.tops.append('func vrname(i: Int) -> String {\n'
                  '    return "name number {i} long enough for the heap"\n}')
    g.tops.append(
        'object VRBook {\n    var items: [String]\n    var title: String\n'
        '    init() {\n        self.items = [vrname(30), vrname(31)]\n'
        '        self.title = vrname(7)\n    }\n'
        '    func flush(f: func() -> Void) {\n        val v = self.items.view()\n        f()\n'
        '        println(v[1].upper())\n    }\n}')
    g.tops.append('object VRLib {\n    var b: shared VRBook\n'
                  '    init(b: shared VRBook) {\n        self.b = b\n    }\n}')
    g.tops.append('object VRReg {\n    var b: shared VRBook\n'
                  '    init() {\n        self.b = shared VRBook()\n    }\n'
                  '    func reset() {\n        self.b = shared VRBook()\n    }\n}')
    g.tops.append('object VROuter {\n    var inner: shared VRReg\n'
                  '    init() {\n        self.inner = shared VRReg()\n    }\n}')
    g.tops.append('var vrg: shared VRBook = shared VRBook()')
    g.tops.append('var vrg2: shared VRBook = shared VRBook()')
    g.tops.append('var vrlib: VRLib = VRLib(shared VRBook())')
    g.tops.append('var vrlib2: VRLib = VRLib(shared VRBook())')
    g.tops.append('var vrs: [shared VRBook] = [shared VRBook(), shared VRBook()]')
    g.tops.append('var vrs2: [shared VRBook] = [shared VRBook()]')
    g.tops.append('var vrreg: shared VRReg = shared VRReg()')
    g.tops.append('var vrout: VROuter = VROuter()')
    g.tops.append('var vrtitle: String = vrname(1)')
    g.tops.append(f'func vrfirst(v: View[String]) -> View[String] {{\n    return v.slice(0, 2)\n}}')
    g.tops.append(f'func vrshow(v: {vt}, f: func() -> Void) {{\n    f()\n    {read}\n}}')
    g.tops.append(f'func vrouter(v: {vt}, f: func() -> Void) {{\n    vrshow(v, f)\n}}')
    g.tops.append(f'func vrlook(v: {vt}, n: Int) {{\n    {read}\n    println("{{n}}")\n}}')
    g.tops.append('func vrnop() {\n    println("nothing")\n}')

    b = Body()
    handle = {'global': 'vrg', 'gfield': 'vrlib.b', 'gelem': 'vrs[0]', 'ghandle': 'vrreg.b',
              'lhandle': 'vrr.b', 'nested': 'vrout.inner.b', 'vparam': 'v[0]'}[reach]
    if reach == 'lhandle':
        b.line('val vrr: shared VRReg = shared VRReg()')
    does = {('global', 'assign'): 'vrg = shared VRBook()',
            ('gfield', 'assign'): 'vrlib.b = shared VRBook()',
            ('gfield', 'whole'): 'vrlib = VRLib(shared VRBook())',
            ('gelem', 'assign'): 'vrs[0] = shared VRBook()',
            ('gelem', 'clear'): 'vrs.clear()',
            ('ghandle', 'assign'): 'vrreg.b = shared VRBook()',
            ('ghandle', 'method'): 'vrreg.reset()',
            ('lhandle', 'method'): 'vrr.reset()',
            ('nested', 'assign'): 'vrout.inner.b = shared VRBook()',
            ('nested', 'whole'): 'vrout.inner = shared VRReg()',
            ('vparam', 'assign'): 'vrs[0] = shared VRBook()',
            ('vparam', 'clear'): 'vrs.clear()'}[(reach, change)]
    if near == 'other':
        # another place of the same kind; behind a handle, a place that
        # holds no handle (two places behind references that hold a handle
        # of one type are compared by that type, and may be one)
        does = {'global': 'vrg2 = shared VRBook()', 'gfield': 'vrlib2.b = shared VRBook()',
                'gelem': 'vrs2.clear()'}.get(reach, 'vrtitle = vrname(3)')
    elif near == 'nop':
        does = 'println("nothing")'
    if reach != 'lhandle':
        g.tops.append(f'func vrchg() {{\n    {does}\n}}')
        g.tops.append(f'func vrchgn() -> Int {{\n    {does}\n    return 1\n}}')
        g.tops.append(f'func vrcallee(v: {vt}) {{\n    vrchg()\n    {read}\n}}')
        named, inner = 'vrchg', 'vrchg()'
    else:
        named, inner = None, does
    through = handle
    if near == 'valcopy':
        b.line(f'val vrk = {handle}')
        through = 'vrk'
    take = {'list': f'{through}.items.view()', 'slice': f'{through}.items.view().slice(0, 2)',
            'bytes': f'{through}.title.bytes()', 'made': f'vrfirst({through}.items.view())'}[view]
    lam = f'func() {{\n    {inner}\n}}'
    given = named if route in ('named', 'handed') and named else lam
    if reach == 'vparam':
        # the view is taken in a function that has a view of the list
        g.tops.append(f'func vrvp(v: View[shared VRBook], f: func() -> Void) {{\n'
                      f'    vrshow({take}, f)\n}}')
        if route == 'bound':
            b.line(f'val vrf = {lam}')
            given = 'vrf'
        if near == 'after':
            b.line('vrvp(vrs.view(), vrnop)')
            b.line(inner)
        else:
            b.line(f'vrvp(vrs.view(), {given})')
    elif near == 'after':
        b.line(f'vrshow({take}, vrnop)')
        b.line(inner)
    elif near == 'receiver':
        if route == 'bound':
            b.line(f'val vrf = {lam}')
            given = 'vrf'
        b.line(f'{through}.flush({given})')
    elif route == 'bound':
        b.line(f'val vrf = {lam}')
        b.line(f'vrshow({take}, vrf)')
    elif route == 'callee':
        b.line(f'vrcallee({take})')
    elif route == 'later':
        b.line(f'vrlook({take}, vrchgn())')
    elif route == 'handed':
        b.line(f'vrouter({take}, {given})')
    else:
        b.line(f'vrshow({take}, {given})')
    b.line('println("{vrg.items.len()} {vrlib.b.items.len()} {vrs.len()} {vrreg.b.items.len()}")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.kept = not g.safe
    g.view_loop = False
    g.loop_stops = False
    g.stale_only = False
    return b


def area_viewwrite(g):
    """A write through a view (#2403, #2404, #2405).

    A write through a `ViewMut` replaces a value where it sits. A view of
    that value, or of a part of it, read afterwards reads what the write
    freed: E0370 on every build (`g.expect == 'always'`). The view the
    write goes through, a slice of it and any other view of the list stay
    good.

    `writer` is the view written through: a `val`, a `var`, a `slice`, the
    view made in the statement (`stmt`), a parameter of the function that
    does it all (`param`), a `var` that is a view of one of two lists
    (`either`), the result of a function that is given the view (`result`).
    `part` is what the other view is of: the `items` of the element, the
    `bytes` of its label. `taken` says whether it was taken through the
    writer or of the list. `write` is the part assigned, the whole `elem`,
    or the label appended to (`append`). `shape`: the read comes `after`
    the write, or before it in a `loop` whose next round reads again.

    Near misses, accepted and clean under valgrind: the view is read
    `before` the write only, the `other` part of the element is written,
    a number of the element is written (`scalar`), the view is taken
    again after the write (`retake`), the view is of a part of an element
    of the `twin` list, the view that is read is of the `whole` list.

    `via` (#2436): the write is a statement (`stmt`) or is made by what is
    `given` the writable view: a function with a name (`func`), a lambda
    bound to a `val` (`lambda`), a method (`method`), a function held as a
    value (`value`). A writable view given for a `ViewMut` parameter is a
    write of an element whatever the function does, on every build, so the
    near misses `other` and `scalar` are not near misses of `given`; its
    own is `lent`, the view given to a function that takes a read-only
    `View`. The writer `result` gives the view to the function it is the
    result of, so with it `other` and `scalar` are breaks too
    (`resultgiven`) and `lent` is not drawn.

    `helper` (#2436): the view of the `items` is the result of a function
    that is given a view of the whole list. The caller holds it as a view
    of something under the list, which a write of any part of an element
    ends: `other` and `scalar` are not its near misses.

    `ro`: a write through a read-only `View` (held by a `val`, a `var`, a
    parameter, made in the statement, the read-only form of a writable
    one): a field, a number, a list of the element added to, an element of
    it assigned, a method that changes the element. E0235 on every build.
    Its near miss is the same write through the writable view (`rw`), for
    a field and a number."""
    g.family = 'viewwrite'
    top(g, 'func vwname(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
    top(g, 'func vwflag() -> Bool {\n    return true\n}')
    top(g, 'object VWIn {\n    var label: String\n    var items: [String]\n    var n: Int\n'
           '    init(i: Int) {\n        self.label = vwname(i)\n        self.items = [vwname(i + 200)]\n'
           '        self.n = i\n    }\n    func rename(s: String) {\n        self.label = s\n    }\n}')
    where = g.pick('local', 'global')
    L = 'gs' if where == 'local' else 'vwgs'
    T = 'hs' if where == 'local' else 'vwhs'
    decl = []
    if where == 'local':
        decl += ['var gs = [VWIn(1), VWIn(2)]', 'var hs = [VWIn(3), VWIn(4)]']
    else:
        top(g, 'var vwgs: [VWIn] = [VWIn(1), VWIn(2)]')
        top(g, 'var vwhs: [VWIn] = [VWIn(3), VWIn(4)]')
    b = Body()

    if g.chance(0.3):
        # ---- a write through a read-only view, and its writable twin
        holder = g.pick('val', 'var', 'param', 'stmt', 'as_view')
        write = g.pick('field', 'scalar', 'compound', 'push', 'set', 'method')
        rw = g.chance(0.25) and write in ('field', 'scalar', 'compound')
        g.tag('viewwrite', 'ro', where, holder, write, 'rw' if rw else 'breaks')
        make = f'{L}.view_mut()' if rw else f'{L}.view()'
        vt = 'ViewMut[VWIn]' if rw else 'View[VWIn]'
        stmts = []
        if holder == 'stmt':
            V = make
        elif holder == 'as_view' and not rw:
            stmts.append(f'val vwm = {L}.view_mut()')
            V = 'vwm.as_view()'
        elif holder == 'param':
            V = 'v'
        else:
            stmts.append(f'{"var" if holder == "var" else "val"} v = {make}')
            V = 'v'
        stmts.append({'field': f'{V}[0].label = vwname(5)', 'scalar': f'{V}[1].n = 9',
                      'compound': f'{V}[1].n += 9', 'push': f'{V}[0].items.push(vwname(5))',
                      'set': f'{V}[0].items[0] = vwname(5)',
                      'method': f'{V}[0].rename(vwname(5))'}[write])
        for x in decl:
            b.line(x)
        if holder == 'param':
            top(g, f'func vwwork(v: {vt}) {{\n' + '\n'.join('    ' + x for x in stmts) + '\n}')
            b.line(f'vwwork({make})')
        else:
            for x in stmts:
                b.line(x)
        b.line(f'println("{{{L}[0].label}} {{{L}[1].n}} {{{L}[0].items.len()}}")')
        b.line(f'println("{{{T}.len()}}")')
        g.safe = rw
        g.must = False
        g.expect = 'safe' if rw else 'always'
        g.code = 'E0235'
        return b

    writer = g.pick('val', 'val', 'var', 'slice', 'stmt', 'param', 'either', 'result')
    part = g.pick('items', 'bytes')
    taken = g.pick('writer', 'list')
    if writer == 'stmt' or (writer == 'param' and taken == 'list'):
        taken = 'list' if writer == 'stmt' else 'writer'
    write = g.pick('part', 'part', 'elem', 'append' if part == 'bytes' else 'elem')
    shape = g.pick('after', 'after', 'loop')
    near = g.pick(None, None, None, 'before', 'other', 'scalar', 'retake', 'twin', 'whole')
    if near in ('before', 'retake'):
        shape = 'after'
    if near in ('other', 'scalar'):
        write = 'part'
    if writer == 'either' and near == 'twin':
        near = 'before'     # the writer may be a view of the twin
    if writer == 'param' and near == 'twin' and where == 'local':
        near = 'other'
    if near in ('other', 'scalar'):
        write = 'part'
    if near in ('before', 'retake'):
        shape = 'after'
    # Who writes (#2436). Drawn from a copy of the stream, so the other
    # draws of a seed are the ones they were before.
    side = random.Random()
    side.setstate(g.rng.getstate())
    via = 'given' if side.random() < 0.35 else 'stmt'
    how = side.choice(('func', 'func', 'lambda', 'method', 'value'))
    if via == 'given' and near in ('other', 'scalar'):
        near = 'lent' if writer != 'result' else 'before'
        shape = 'after' if near == 'before' else shape
    if via == 'given' and near == 'retake' and writer == 'param':
        # with the checker on, a view of a part of a view parameter that is
        # taken again after the call is the clash of the caller (#2736)
        near = 'before'
    helper = part == 'items' and near != 'whole' and side.random() < 0.2
    if helper and near in ('other', 'scalar'):
        near = 'before'
        shape = 'after'
    resultgiven = via == 'stmt' and writer == 'result' and near in ('other', 'scalar')
    g.tag('viewwrite', where, writer, part, taken, write, shape,
          'resultgiven' if resultgiven else near or 'breaks')
    g.tag(via, *((how,) if via == 'given' and near != 'lent' else ()))
    if helper:
        g.tag('helper')

    stmts = []
    if writer in ('val', 'var'):
        stmts.append(f'{writer} m = {L}.view_mut()')
        W = 'm'
    elif writer == 'slice':
        stmts.append(f'val m = {L}.view_mut().slice(0, 2)')
        W = 'm'
    elif writer == 'stmt':
        W = f'{L}.view_mut()'
    elif writer == 'param':
        W = 'm'
    elif writer == 'either':
        stmts.append(f'var m = {T}.view_mut()')
        stmts.append(f'if vwflag() {{\n    m = {L}.view_mut()\n}}')
        W = 'm'
    else:
        top(g, 'func vwfirst(m: ViewMut[VWIn]) -> ViewMut[VWIn] {\n    return m.slice(0, 1)\n}')
        stmts.append(f'val m = {L}.view_mut()')
        W = 'vwfirst(m)'
    # the view that is read
    base = (W if writer != 'result' else 'm') if taken == 'writer' else L
    if near == 'twin':
        base = T
    if near == 'whole':
        take = f'{L}.view()' if writer in ('stmt', 'param') and taken == 'list' and writer == 'stmt' else \
               (f'{base}.as_view()' if taken == 'writer' else f'{L}.view()')
        read = 'println("{v[0].n} {v.len()}")'
    elif helper:
        top(g, 'func vwitems(w: View[VWIn]) -> View[String] {\n    return w[0].items.view()\n}')
        take = f'vwitems({base}.as_view())' if taken == 'writer' and near != 'twin' else \
               f'vwitems({base}.view())'
        read = 'println(v[0])'
    elif part == 'items':
        take = f'{base}[0].items.view()'
        read = 'println(v[0])'
    else:
        take = f'{base}[0].label.bytes()'
        read = 'println("{v[0]}")'
    stmts.append(f'{"var" if near == "retake" else "val"} v = {take}')
    if near == 'other':
        change = f'{W}[0].label = vwname(5)' if part == 'items' else f'{W}[0].items = [vwname(5)]'
    elif near == 'scalar':
        change = f'{W}[0].n = 5'
    elif write == 'elem':
        change = f'{W}[0] = VWIn(7)'
    elif write == 'append':
        change = f'{W}[0].label += " and a tail that makes the string move to a new block"'
    elif part == 'items':
        change = f'{W}[0].items = [vwname(5)]'
    else:
        change = f'{W}[0].label = vwname(5)'
    if via == 'given' and near == 'lent':
        top(g, 'func vwlook(w: View[VWIn]) -> Int {\n    return w[0].n + w.len()\n}')
        change = f'println("{{vwlook({W})}}")'
    elif via == 'given':
        body = change.replace(W + '[0]', 'w[0]')
        if how == 'lambda':
            stmts.insert(0, 'val vwput = func(w: ViewMut[VWIn]) {\n    ' + body + '\n}')
            change = f'vwput({W})'
        elif how == 'method':
            top(g, 'object VWTool {\n    val k: Int\n    func put(w: ViewMut[VWIn]) {\n        '
                   + body + '\n    }\n}')
            stmts.insert(0, 'var vwtool = VWTool(1)')
            change = f'vwtool.put({W})'
        else:
            top(g, 'func vwput(w: ViewMut[VWIn]) {\n    ' + body + '\n}')
            if how == 'value':
                stmts.insert(0, 'val vwputv = vwput')
            change = f'vwputv({W})' if how == 'value' else f'vwput({W})'
    if shape == 'loop':
        stmts.append('for i in range(2) {\n    ' + read + '\n    ' + change + '\n}')
    elif near == 'before':
        stmts += [read, change]
    elif near == 'retake':
        stmts += [read, change, f'v = {take}', read]
    else:
        stmts += [change, read]

    for x in decl:
        b.line(x)
    if writer == 'param':
        top(g, 'func vwwork(m: ViewMut[VWIn]) {\n' + '\n'.join('    ' + ind(x) for x in stmts) + '\n}')
        b.line(f'vwwork({L}.view_mut())')
    else:
        for x in stmts:
            b.line(x)
    b.line(f'println("{{{L}[0].label}} {{{L}[0].items[0]}} {{{L}[0].n}}")')
    b.line(f'println("{{{T}.len()}}")')
    g.safe = near is not None and not resultgiven
    g.must = False
    g.expect = 'safe' if g.safe else 'always'
    g.code = 'E0370'
    return b


def area_viewtask(g):
    """A task that changes what a view is a view of (#2843).

    The block of a `spawn` may run from the `spawn` on. What it changes is
    changed there for every view the function holds, and again at the
    `await` of its handle for a view taken in between: E0370 on every
    build, as for the change written as a statement. What a function the
    block calls changes by itself, and what the block of a task that a
    called function starts changes, is E0377 on every build (#2840): the
    view is of a global there.

    `where`: the list or the String is a `local` of the function or a
    `global`. `of`: the view is of a `list` of Strings, of the `items` or
    of the `bytes` of the label of an element of a list of objects, of the
    bytes of a `string`. `via`, how the task makes the change: a statement
    of its block (`stmt`), a function that is given the place for a `var`
    parameter (`var`), a task the block starts and awaits (`nested`), a
    writable view given to a function that writes (`given`, a list of
    objects), a function that changes the global by itself (`gfunc`); or
    the function that holds the view calls one that starts the task
    (`starter`), by its name, through a second function (`chain`) or as a
    method (`method`). `handle`: the task is awaited as a statement or for
    its `result`. `shape`: the view is read `after` the await, is taken
    `between` the spawn and the await and read after the await, or is
    read `after` in a loop whose next round reads it again (`loop`).
    `named`: the handle that is awaited is the `val` of the spawn, a
    `var`, another name it was moved to (`moved`) or is taken where it is
    awaited (`inline`). `holder`: the view is a parameter of the function
    that starts the task, given a view of the global by its caller, where
    the clash is reported (E0377).

    Near misses, accepted in every mode and clean under valgrind, for a
    local (a task that writes a global is the thread rule's with the
    checker on): the view is read `before` the spawn only, is taken again
    after the await (`retake`), or the task changes the `twin`."""
    g.family = 'viewtask'
    top(g, 'func vtname(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
    top(g, 'object VTIn {\n    var label: String\n    var items: [String]\n    var n: Int\n'
           '    init(i: Int) {\n        self.label = vtname(i)\n        self.items = [vtname(i + 200)]\n'
           '        self.n = i\n    }\n}')
    where = g.pick('local', 'local', 'global')
    of = g.pick('list', 'items', 'bytes', 'string')
    near = g.pick(None, None, None, 'before', 'retake', 'twin') if where == 'local' else None
    via = g.pick('stmt', 'stmt', 'var', 'nested', 'given')
    if where == 'global':
        via = g.pick('stmt', 'var', 'nested', 'given', 'gfunc', 'starter', 'starter', 'chain', 'method')
    if via == 'given' and of not in ('items', 'bytes'):
        via = 'stmt'
    handle = g.pick('stmt', 'stmt', 'result')
    shape = g.pick('after', 'after', 'between', 'loop')
    called = via in ('starter', 'chain', 'method')
    if called or near:
        shape = 'after'
    if called:
        handle = 'stmt'
    # How the handle is named where it is awaited: the `val` of the spawn,
    # a `var`, another name it was moved to, or taken where it is awaited.
    # (A list is not captured by a task that is not awaited by the `val`
    # of its spawn, E0328.) `holder`: the view is a parameter of the
    # function that starts the task, and the caller gives a view of the
    # global: the clash is the caller's.
    named = g.pick('val', 'val', 'var', 'moved', 'inline')
    if called or near or not (of == 'string' or via == 'gfunc') or shape == 'loop':
        # (near: with the checker on, the thread rule does not follow a
        # handle to another name, E0379)
        named = 'val'
    holder = where == 'global' and not called and shape == 'after' and g.chance(0.3)
    g.tag('viewtask', where, of, via, handle, shape, near or 'breaks', named,
          *(('holder',) if holder else ()))

    # the place, its twin, and their declarations
    kind = {'list': '[String]', 'items': '[VTIn]', 'bytes': '[VTIn]', 'string': 'String'}[of]
    init = {'list': '[vtname({0}), vtname({1})]', 'items': '[VTIn({0}), VTIn({1})]',
            'bytes': '[VTIn({0}), VTIn({1})]', 'string': 'vtname({0})'}[of]
    L, T = ('xs', 'ys') if where == 'local' else ('vtxs', 'vtys')
    decl = []
    if where == 'local':
        decl += [f'var {L} = ' + init.format(1, 2), f'var {T} = ' + init.format(3, 4)]
    else:
        top(g, f'var {L}: {kind} = ' + init.format(1, 2))
        top(g, f'var {T}: {kind} = ' + init.format(3, 4))

    def changes(place, param=False):
        # the change of `place`, as a statement
        if of == 'list':
            return f'for i in range(50) {{\n    {place}.push(vtname(9))\n}}'
        if of == 'items':
            return f'{place}[0].items = [vtname(5)]'
        if of == 'bytes':
            return f'{place}[0].label = vtname(5)'
        return f'{place} = vtname(6)'

    P = T if near == 'twin' else L
    take = {'list': f'{L}.view()', 'items': f'{L}[0].items.view()',
            'bytes': f'{L}[0].label.bytes()', 'string': f'{L}.bytes()'}[of]
    read = 'println(v[0])' if of in ('list', 'items') else 'println("{v[0]}")'
    change = changes(P)
    if via == 'var':
        top(g, f'func vtchange(var p: {kind}) {{\n    ' + ind(changes('p')) + '\n}')
        change = f'vtchange({P})'
    elif via == 'given':
        top(g, 'func vtput(w: ViewMut[VTIn]) {\n    w[0] = VTIn(7)\n}')
        change = f'vtput({P}.view_mut())'
    elif via == 'gfunc':
        top(g, 'func vtglobal() {\n    ' + ind(changes(P)) + '\n}')
        change = 'vtglobal()'
    elif via == 'nested':
        change = 'val u = spawn("vt-inner") {\n    ' + ind(change) + '\n}\nawait u'
    H = 't.take()' if named == 'inline' else 'u' if named == 'moved' else 't'
    if handle == 'result':
        spawn = 'val t = spawn("vt") {\n    ' + ind(change) + '\n    return 1\n}'
        wait = f'val r = await {H}\nprintln("{{r}}")'
    else:
        spawn = 'val t = spawn("vt") {\n    ' + ind(change) + '\n}'
        wait = f'await {H}'
    if named == 'var':
        spawn = 'var' + spawn[3:]
    elif named == 'moved':
        spawn += '\nval u = t.take()'
    if called:
        start = 'func vtstart() {\n    ' + ind(spawn) + '\n    await t\n}'
        if via == 'method':
            top(g, 'object VTTool {\n    val k: Int\n    readonly ' + ind(start) + '\n}')
            decl.append('val vttool = VTTool(1)')
            task = ['vttool.vtstart()']
        else:
            top(g, start)
            if via == 'chain':
                top(g, 'func vtouter() {\n    vtstart()\n}')
            task = ['vtouter()' if via == 'chain' else 'vtstart()']
    else:
        task = [spawn, wait]

    view = f'{"var" if near == "retake" else "val"} v = {take}'
    if shape == 'between':
        stmts = [spawn, view, wait, read]
    elif shape == 'loop':
        stmts = [view, 'for k in range(2) {\n    ' + read + '\n    '
                 + '\n    '.join(ind(x) for x in task) + '\n}']
    elif near == 'before':
        stmts = [view, read] + task
    elif near == 'retake':
        stmts = [view, read] + task + [f'v = {take}', read]
    else:
        stmts = [view] + task + [read]

    b = Body()
    if holder:
        vt = 'View[String]' if of in ('list', 'items') else 'View[UInt8]'
        top(g, f'func vtuse(v: {vt}) {{\n' + '\n'.join('    ' + ind(x) for x in stmts[1:]) + '\n}')
        stmts = [f'vtuse({take})']
    for x in decl + stmts:
        b.line(x)
    if of in ('items', 'bytes'):
        b.line(f'println("{{{L}[0].label}} {{{L}[0].items[0]}} {{{T}[0].label}}")')
    elif of == 'list':
        b.line(f'println("{{{L}.len()}} {{{T}.len()}}")')
    else:
        b.line(f'println("{{{L}}} {{{T}}}")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'always'
    g.code = 'E0377' if called or via == 'gfunc' or holder else 'E0370'
    return b


def area_viewelem(g):
    """A view of a part of an element of a view that has no one name, read
    after a function that was called changed the part (#2721). A `var`
    view that is assigned is a view of one list or another; a view taken
    of something inside one of its elements is held under each of them.

    `reach` is how the `var` comes to have no one name: it is assigned the
    view it had (`assign`), a view of the list under an `if` after a view
    of the twin (`either`), a slice of itself (`slice`), a view in a
    `while` loop (`while`), or it copies a view parameter and is assigned
    a slice of it (`param`: the hold is the caller's to answer for, a
    clash). `elem` is how the element is named: `r[0]` (`index`), the
    variable of a loop over `r` (`loop`), an element of a slice of `r`
    bound to a `val` (`slice`), an
    element of a view of a list inside `r[0]` (`second`), the variable of
    a loop over that list (`inner`). `part` is what the view is of: the
    `bytes` of a String of the element, a list of it (`items`). `change`:
    the `part` is given another value or grows, or the `elem` of the
    global list is replaced.

    Near misses, accepted and clean under valgrind: the view is read
    `before` the call only, it is taken again after it (`retake`), the
    `twin` list is changed, the `other` part of the element is."""
    g.family = 'elemwrite'
    top(g, 'func vename(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
    top(g, 'func veflag() -> Bool {\n    return true\n}')
    top(g, 'object VESub {\n    var label: String\n    var items: [String]\n'
           '    init(i: Int) {\n        self.label = vename(i)\n        self.items = [vename(i + 200)]\n    }\n}')
    top(g, 'object VEIn {\n    var label: String\n    var items: [String]\n    var subs: [VESub]\n'
           '    init(i: Int) {\n        self.label = vename(i)\n        self.items = [vename(i + 200)]\n'
           '        self.subs = [VESub(i + 400), VESub(i + 600)]\n    }\n}')
    top(g, 'var vegs: [VEIn] = [VEIn(1), VEIn(2)]')
    top(g, 'var vehs: [VEIn] = [VEIn(3), VEIn(4)]')
    reach = g.pick('assign', 'assign', 'either', 'slice', 'while', 'param')
    elem = g.pick('index', 'index', 'loop', 'slice', 'second', 'inner')
    part = g.pick('bytes', 'items')
    change = g.pick('part', 'part', 'elem')
    near = g.pick(None, None, None, 'before', 'retake', 'twin', 'other')
    looped = elem in ('loop', 'inner')
    if looped and near in ('before', 'retake', 'other'):
        # (a change of the element under the loop is the rule of #1538)
        near = 'twin'
    if reach == 'either' and near == 'twin':
        # the view may be a view of the twin
        near = None if looped else 'before'
    if near == 'retake' and (reach == 'param' or elem == 'second'):
        # a clash is the caller's whatever is read after the change (as
        # with a `val`), and the view of the inner list is not taken again
        near = 'before'
    if near == 'other':
        change = 'part'
    g.tag('viewelem', reach, elem, part, change, near or 'breaks')

    L = 'v' if reach == 'param' else 'vegs.view()'
    setup = {'assign': [f'var r = {L}', f'r = {L}'],
             'either': ['var r = vehs.view()', 'if veflag() {\n    r = vegs.view()\n}'],
             'slice': [f'var r = {L}', 'r = r.slice(0, 2)'],
             'while': [f'var r = {L}', 'var vei = 0',
                       f'while vei < 2 {{\n    r = {L}.slice(0, 2)\n    vei += 1\n}}'],
             'param': ['var r = v', 'r = v.slice(0, 2)']}[reach]
    deep = elem in ('second', 'inner')
    G = 'vehs' if near == 'twin' else 'vegs'
    P = f'{G}[0].subs[0]' if deep else f'{G}[0]'
    changed = part if near != 'other' else ('items' if part == 'bytes' else 'bytes')
    if change == 'elem':
        body = f'{G}[0] = VEIn(7)'
    elif changed == 'bytes':
        body = f'{P}.label = vename(5)'
    else:
        body = f'for i in range(200) {{\n        {P}.items.push(vename(i))\n    }}'
    top(g, 'func vechange() {\n    ' + body + '\n}')
    E = {'index': 'r[0]', 'loop': 'e', 'slice': 'q[0]', 'second': 't[0]',
         'inner': 's'}[elem]
    take = f'{E}.label.bytes()' if part == 'bytes' else f'{E}.items.view()'
    read = 'println("{w[0]}")' if part == 'bytes' else 'println(w[0])'
    use = [f'{"var" if near == "retake" else "val"} w = {take}']
    if near == 'before':
        use += [read, 'vechange()']
    elif near == 'retake':
        use += [read, 'vechange()', f'w = {take}', read]
    else:
        use += ['vechange()', read]
    stmts = list(setup)
    if elem == 'second':
        stmts.append('val t = r[0].subs.view()')
    if elem == 'slice':
        stmts.append('val q = r.slice(0, 1)')
    if looped:
        head = 'for e in r' if elem == 'loop' else 'for s in r[0].subs'
        stmts.append(head + ' {\n' + '\n'.join('    ' + x for x in use) + '\n    break\n}')
    else:
        stmts += use
    b = Body()
    if reach == 'param':
        top(g, 'func vework(v: View[VEIn]) {\n' + '\n'.join('    ' + ind(x) for x in stmts) + '\n}')
        b.line('vework(vegs.view())')
    else:
        for x in stmts:
            b.line(x)
    b.line('println("{vegs.len()} {vehs.len()}")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    # The variable of a loop is kept for the round (#2287): a view of its
    # String reads the copy, and a list of it that moves stops the program
    # at the pin. Rejected all the same, as under a `val` view.
    g.kept = looped and not g.safe
    if g.kept:
        g.tag('obj')
    return b


def area_viewblock(g):
    """A view read after the block of what it is a view of has ended (#2710).

    A `var` view of the function is assigned a view of a value declared in
    a block inside its own and is read after that block ended: E0369 on
    every build (`g.expect == 'always'`).

    `kind` `direct`: `block` is the block the source is declared in (`if`,
    `else`, the body of a `while` or a `for`, a `match` arm, a loop left by
    `break`, a round left by `continue` with the read on a later round, an
    `if` with the read in a deferred statement of the function, a variable
    of the block `between` that is assigned first). `source` is what the
    view is of: a `list`, a writable view of one (`mut`), the `bytes` of a
    String, a `slice`, a `copy` of a view, the `result` of a function that
    is given the list, the list in a `field` of an object, the bytes of an
    `elem` of a list.

    `kind` `loopvar` and `payload`: the view is taken through the variable
    of a `for` loop or a binding of a `match` arm, which are names for a
    value that sits elsewhere. `part` `list`: the view is of a list the
    element or the payload owns, which is read where it is. The loop or the
    match is over a temporary (`temp`), a value of an `inner` block, a
    `val` view of a list of an inner block (`inner_view`): E0369. Or over a
    value of the function that is changed by name after the loop or the
    match, while the view is read later (`after_change`): E0370. `part`
    `bytes`: the view is of the bytes of a String of the element or the
    payload, which may sit in a copy made for the round or the arm: read
    after the loop or the arm it is E0369 whatever the loop or the match
    is over (`outer` too).

    `kind` `loopmatch`: the match is on the variable of a loop over a list
    of the function, and the view is of a list payload. An element of enum
    type is a value of the round: read after the loop it is E0369.

    Near misses, accepted in every mode and clean under valgrind: the
    variable is assigned another view before the block ends (`reassign`),
    is read inside the block only (`inside`), is not read again
    (`unread`), the source is declared in the block of the variable
    (`outer`: for a loop or a match with `list`, what it is over; for
    `after_change`, the change comes before the loop or the match).

    `where`: the statements are the scenario's (`body`) or a function's it
    calls (`callee`).

    `route` (#2823, `kind` `direct`, on a copy of the stream): the variable
    is not assigned where the view is taken. It is given to a function for
    a `var` view parameter, beside the value of the inner block, and the
    function assigns the parameter a view of that argument: a named
    function (`fn`), one that hands both on to it (`relay`), a method
    (`method`), a method called through an interface (`iface`, breaks
    only: an interface method is judged by its signature, #2741). The
    same errors and the same near misses as for the assignment. `reads`:
    the function reads the parameter before it assigns it, and the call
    is in a loop with the read inside the round only, which is a near
    miss for a function that assigns first: here the call of the second
    round reads the view of the list of the first, E0369."""
    g.family = 'viewblock'
    top(g, 'func vbname(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
    top(g, 'func vbflag() -> Bool {\n    return true\n}')
    top(g, 'var vbys: [String] = [vbname(3), vbname(4)]')
    kind = g.pick('direct', 'direct', 'direct', 'loopvar', 'payload', 'loopmatch')
    where = g.pick('body', 'callee')
    stmts = []
    code = 'E0369'
    read = 'println("{keep.len()} {keep[0]}")'

    if kind == 'direct':
        block = g.pick('if', 'else', 'while', 'for', 'arm', 'break', 'continue', 'defer', 'between')
        source = g.pick('list', 'mut', 'bytes', 'slice', 'copy', 'result', 'field', 'elem')
        near = g.pick(None, None, None, 'reassign', 'inside', 'unread', 'outer')
        if near in ('reassign', 'inside', 'unread') and block in ('break', 'continue', 'defer', 'between'):
            block = g.pick('if', 'else', 'while', 'for', 'arm')
        # How the view gets into the variable (#2823). Drawn from a copy
        # of the stream, so the programs of the other seeds are the ones
        # they were before it was drawn.
        side = random.Random()
        side.setstate(g.rng.getstate())
        route = side.choice((None, None, None, 'fn', 'relay', 'method', 'iface', 'reads'))
        given = {'list': ('l', 't'), 'slice': ('s', 't'), 'bytes': ('b', 't'), 'copy': ('v', 'w'),
                 'field': ('l', 't.items'), 'elem': ('b', 't[1]')}.get(source)
        if not given or (route == 'iface' and near):
            route = None
        if route == 'reads':
            near = None
            if block not in ('while', 'for'):
                block = side.choice(('while', 'for'))
        g.tag('viewblock', kind, where, block, source, near or 'breaks')
        keep0 = 'vbys.view()'
        decl = ['val t = [vbname(1), vbname(2)]']
        take = 't.view()'
        if source == 'mut':
            stmts.append('var vbzs = [vbname(8)]')
            keep0 = 'vbzs.view_mut()'
            decl = ['var t = [vbname(1), vbname(2)]']
            take = 't.view_mut()'
        elif source == 'bytes':
            keep0 = 'vbys[0].bytes()'
            decl = ['val t = vbname(7)']
            take = 't.bytes()'
        elif source == 'slice':
            take = 't.view().slice(0, 1)'
        elif source == 'copy':
            decl.append('val w = t.view()')
            take = 'w'
        elif source == 'result':
            top(g, 'func vbfirst(v: View[String]) -> View[String] {\n    return v.slice(0, 1)\n}')
            take = 'vbfirst(t)'
        elif source == 'field':
            top(g, 'object VBRow {\n    val tag: String\n    val items: [String]\n}')
            decl = ['val t = VBRow(vbname(1), [vbname(2)])']
            take = 't.items.view()'
        elif source == 'elem':
            keep0 = 'vbys[0].bytes()'
            take = 't[1].bytes()'
        give = None
        if route:
            g.tag('varparam', route)
            form, arg = given
            ptype, vtype, value = {
                'l': ('[String]', 'View[String]', 'a.view()'),
                's': ('[String]', 'View[String]', 'a.view().slice(0, 1)'),
                'b': ('String', 'Bytes', 'a.bytes()'),
                'v': ('View[String]', 'View[String]', 'a')}[form]
            sig = f'(a: {ptype}, var out: {vtype})'
            body1 = f'out = {value}'
            if route == 'reads':
                top(g, f'func vbread{form}{sig} {{\n    println("{{out.len()}}")\n    {body1}\n}}')
                give = f'vbread{form}({arg}, {{}})'
            elif route in ('fn', 'relay'):
                top(g, f'func vbput{form}{sig} {{\n    {body1}\n}}')
                give = f'vbput{form}({arg}, {{}})'
                if route == 'relay':
                    top(g, f'func vbrelay{form}{sig} {{\n    vbput{form}(a, out)\n}}')
                    give = f'vbrelay{form}({arg}, {{}})'
            else:
                top(g, f'interface VBPuts{form} {{\n    func put{sig} -> Void\n}}')
                top(g, f'object VBPut{form} impl VBPuts{form} {{\n    var n: Int\n    init() {{\n        self.n = 0\n    }}\n'
                       f'    func put{sig} -> Void {{\n        {body1}\n    }}\n}}')
                stmts.append(f'var vbp = VBPut{form}()' if route == 'method' else
                             f'var vbp: VBPuts{form} = VBPut{form}()')
                give = f'vbp.put({arg}, {{}})'
        stmts.append(f'var keep = {keep0}')
        outer = decl if near == 'outer' else []
        inner = ([] if near == 'outer' else list(decl)) + [give.format('keep') if give else f'keep = {take}']
        after = [read]
        if route == 'reads':
            inner.append(read)
            after = ['println("done")']
        if near == 'reassign':
            inner += [read, f'keep = {keep0}']
        elif near == 'inside':
            inner.append(read)
            after = ['println("done")']
        elif near == 'unread':
            after = ['println("done")']
        body = '\n    '.join(ind(x) for x in inner)
        stmts += outer
        if block == 'if':
            stmts.append('if vbflag() {\n    ' + body + '\n}')
        elif block == 'else':
            stmts.append('if not vbflag() {\n    println("a")\n} else {\n    ' + body + '\n}')
        elif block == 'while':
            stmts += ['var i = 0', 'while i < 2 {\n    ' + body + '\n    i += 1\n}']
        elif block == 'for':
            stmts.append('for i in range(2) {\n    ' + body + '\n}')
        elif block == 'arm':
            stmts.append('match vbys.len() {\n    2 -> {\n        ' + '\n        '.join(ind(x, 2) for x in inner) +
                         '\n    }\n    else -> {}\n}')
        elif block == 'break':
            stmts.append('while true {\n    ' + body + '\n    break\n}')
        elif block == 'continue':
            first = '\n    '.join(ind(x) for x in inner[:-1])
            stmts += ['var i = 0',
                      'while i < 3 {\n    i += 1\n    ' + (first + '\n    ' if first else '') +
                      'if i == 1 {\n        ' + inner[-1] + '\n        continue\n    }\n    ' + read + '\n}']
            after = []
        elif block == 'defer':
            stmts.insert(len(stmts) - len(outer), 'defer {\n    ' + read + '\n}')
            stmts.append('if vbflag() {\n    ' + body + '\n}')
            after = []
        else:
            mid = ([] if near == 'outer' else list(decl)) + [give.format('inner') if give else f'inner = {take}']
            stmts.append(f'if vbflag() {{\n    var inner = {keep0}\n    if vbflag() {{\n        ' +
                         '\n        '.join(ind(x, 2) for x in mid) + '\n    }\n    keep = inner\n}')
        stmts += after
    elif kind == 'loopvar':
        part = g.pick('list', 'list', 'bytes')
        top(g, 'object VBRow {\n    val tag: String\n    val items: [String]\n}')
        if part == 'list':
            over = g.pick('temp', 'inner', 'inner_view', 'after_change')
            near = g.pick(None, None, 'outer')
            stmts.append('var keep = vbys.view()')
            loop = 'for r in {} {{\n    keep = r.items.view()\n}}'
            one = 'VBRow(vbname(1), [vbname(2)])'
            two = '[VBRow(vbname(1), [vbname(2)]), VBRow(vbname(3), [vbname(4)])]'
        else:
            # the bytes of the element may sit in a copy made for the round,
            # wherever the list is declared
            over = g.pick('temp', 'inner', 'inner_view', 'outer')
            near = g.pick(None, None, 'inside')
            stmts.append('var keep = vbys[0].bytes()')
            loop = 'for r in {} {{\n    keep = r.tag.bytes()\n}}'
            if near:
                loop = 'for r in {} {{\n    keep = r.tag.bytes()\n    println("{{keep.len()}}")\n}}'
            one = 'VBRow(vbname(1), [vbname(2)])'
            two = '[VBRow(vbname(1), [vbname(2)]), VBRow(vbname(3), [vbname(4)])]'
        g.tag('viewblock', kind, where, part, over, near or 'breaks')
        out = near == 'outer' or over == 'outer'
        if over == 'temp':
            top(g, 'func vbrows() -> [VBRow] {\n    return [VBRow(vbname(5), [vbname(6)])]\n}')
            if near == 'outer':
                stmts += ['val t = vbrows()', loop.format('t')]
            else:
                stmts.append(loop.format('vbrows()'))
        elif over in ('inner', 'inner_view', 'outer'):
            decl = [f'val t = [{one}]']
            name = 't'
            if over == 'inner_view':
                decl.append('val v = t.view().slice(0, 1)')
                name = 'v'
            if out:
                stmts += decl + ['if vbflag() {\n    ' + ind(loop.format(name)) + '\n}']
            else:
                stmts.append('if vbflag() {\n    ' + '\n    '.join(decl) + '\n    ' +
                             ind(loop.format(name)) + '\n}')
        else:
            code = 'E0370'
            stmts.append(f'var t = {two}')
            change = 't[1] = VBRow(vbname(9), [vbname(10)])'
            stmts += [change, loop.format('t')] if near else [loop.format('t'), change]
        stmts.append('println("done")' if near == 'inside' else read)
    elif kind == 'loopmatch':
        # an element of enum type is a value of the round, and so is its
        # payload, wherever the list is declared
        top(g, 'enum VBMsg {\n    Text(String),\n    Items([String]),\n    Empty,\n}')
        near = g.pick(None, None, 'inside')
        g.tag('viewblock', kind, where, 'list', 'outer', near or 'breaks')
        stmts += ['var keep = vbys.view()', 'val ms = [VBMsg.Items([vbname(1)]), VBMsg.Empty]',
                  'for m in ms {\n    match m {\n        VBMsg.Items(p) -> {\n            keep = p.view()\n' +
                  ('            ' + read + '\n' if near else '') + '        }\n        else -> {}\n    }\n}']
        stmts.append('println("done")' if near else read)
    else:
        part = g.pick('list', 'list', 'bytes')
        top(g, 'enum VBMsg {\n    Text(String),\n    Items([String]),\n    Empty,\n}')
        if part == 'list':
            over = g.pick('temp', 'inner', 'after_change')
            near = g.pick(None, None, 'outer')
            stmts.append('var keep = vbys.view()')
            arm = 'VBMsg.Items(p) -> {\n        keep = p.view()\n    }'
            made = 'VBMsg.Items([vbname(1)])'
        else:
            over = g.pick('temp', 'inner', 'outer')
            near = g.pick(None, None, 'inside')
            stmts.append('var keep = vbys[0].bytes()')
            arm = 'VBMsg.Text(p) -> {\n        keep = p.bytes()\n    }'
            if near:
                arm = 'VBMsg.Text(p) -> {\n        keep = p.bytes()\n        println("{keep.len()}")\n    }'
            made = 'VBMsg.Text(vbname(1))'
        g.tag('viewblock', kind, where, part, over, near or 'breaks')
        match = 'match {} {{\n    ' + arm.replace('{', '{{').replace('}', '}}') + '\n    else -> {{}}\n}}'
        out = near == 'outer' or over == 'outer'
        if over == 'temp':
            top(g, f'func vbmsg() -> VBMsg {{\n    return {made}\n}}')
            if near == 'outer':
                stmts += ['val m = vbmsg()', match.format('m')]
            else:
                stmts.append(match.format('vbmsg()'))
        elif over in ('inner', 'outer'):
            decl = f'val m = {made}'
            if out:
                stmts += [decl, 'if vbflag() {\n    ' + ind(match.format('m')) + '\n}']
            else:
                stmts.append('if vbflag() {\n    ' + decl + '\n    ' + ind(match.format('m')) + '\n}')
        else:
            code = 'E0370'
            stmts.append(f'var m = {made}')
            change = 'm = VBMsg.Empty'
            stmts += [change, match.format('m')] if near else [match.format('m'), change]
        stmts.append('println("done")' if near == 'inside' else read)

    b = Body()
    if where == 'callee':
        top(g, 'func vbwork() {\n' + '\n'.join('    ' + ind(x) for x in stmts) + '\n}')
        b.line('vbwork()')
    else:
        for x in stmts:
            b.line(x)
    b.line('println("{vbys.len()}")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'always'
    g.code = code
    return b


def area_fixedview(g):
    """An array of fixed size or a bounded vector that sits inside an
    element, written through a writable view of it by a function, under a
    `for` loop over the list the element is in (#2749). The function sees
    a view parameter and cannot tell an array from a growable list; the
    call can, and the array lies where the element is, in the bytes the
    loop variable copies.

    `outer` is what the loop is over: a local array of fixed size
    (`fixed`), a bounded vector (`bounded`), a growable list (`list`), the
    same three as globals (`gfixed`, `gbounded`, `global`), an array in a
    field of a global object (`gfield`), an array of arrays (`nested`), an
    array or a list of objects that hold an array of rows (`deep`,
    `deeplist`: the write is two elements down), and the array of rows of
    one element of an outer array (`deepin`). `inner` is the array in the
    element: `fixed` or `bounded`. `write` is what is written through the
    view: an element of it (`elem`), an interface value or a String in
    one (`part`). `own` is what the element owns: an interface value
    (`iface`) or a String (`str`). `route` is how the view reaches the
    function that writes: it is the argument (`named`), the function is
    called by one that was given the view (`relay`) or a slice of it
    (`relays`), the argument is a slice (`slice`), a `val` bound to the
    view (`val`), the result of a function that returns its view argument
    (`back`), the view is made from a `var` parameter the element was
    given to (`helper`) or by a method of the element (`method`), or a
    lambda bound to a `val` gives it (`lambda`, over a global array). `body` and
    `direct` write in the body of the loop, through a `val` view and by
    index: errors of every build.

    Near misses, which every mode accepts and which run clean: the array
    in the element is a growable list (`kids`: its elements are behind
    its buffer, which the loop variable reads where it is now), the
    `other` list is written, the write is `after` the loop, a number is
    written (`plain`), the loop is over indices (`index`).

    A break made by a call is accepted by a build without the checker and
    is E0377 with it. Over a growable list, or a view of one made in the
    header of the loop, the loop variable is kept for the round and the
    run is clean (#2287, #2357); over an array of fixed size or a bounded
    vector the loop reads a copy that owns what it copied and holds the
    places of the interface values (#2136), and the run is clean; a loop
    over a view of such an array kept nothing and read what the
    function released (measured under valgrind for #2749) until its
    round kept an interface value (#2759). The run of a
    break over an array is not asked for either way (`g.stale_only`). A
    method called through an interface is not drawn: it is the rule of
    #2725."""
    g.family = 'elemwrite'
    outer = g.pick('fixed', 'fixed', 'bounded', 'list', 'global', 'gfixed', 'gbounded', 'gfield',
                   'nested', 'deep', 'deeplist', 'deepin')
    inner = g.pick('fixed', 'fixed', 'bounded')
    write = g.pick('elem', 'elem', 'part')
    own = g.pick('iface', 'iface', 'str')
    glob = outer in ('global', 'gfixed', 'gbounded', 'gfield')
    routes = ['named', 'named', 'relay', 'relays', 'slice', 'val', 'back', 'helper', 'method',
              'body', 'direct']
    if glob and outer != 'global':
        # a lambda bound to a `val` that names a growable list is E0328,
        # and one that names a local array of fixed size is another
        # subject (#1768)
        routes.append('lambda')
    route = g.pick(*routes)
    near = g.pick(None, None, None, None, 'kids', 'other', 'after', 'plain', 'index')
    if near == 'kids':
        inner = 'list'
    if near == 'plain':
        write = 'plain'
    # The loop is over the list, or over a view of it made in its header
    # (`overview`): such a loop over an array of fixed size kept nothing
    # of an interface value until #2759.
    # Only with a write made by a call: a write in the body of a loop over
    # a view, the element given to a `var` parameter and a method of the
    # element are the subject of the view check (E0370).
    overview = route not in ('body', 'direct', 'helper', 'method') and near != 'index' and \
        g.pick(False, False, True)
    g.tag('fixedview', outer, inner, write, own, route, near or 'breaks')
    if overview:
        g.tag('overview')

    top(g, 'func fvname(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
    if own == 'iface':
        top(g, 'interface FVShape {\n    readonly func label() -> String\n}')
        top(g, 'object FVCircle impl FVShape {\n    val tag: String\n'
               '    readonly func label() -> String {\n        return self.tag\n    }\n}')
        top(g, 'object FVHolder {\n    var shape: FVShape\n    var n: Int\n    init(i: Int) {\n'
               '        self.shape = FVCircle(fvname(i))\n        self.n = i\n    }\n}')
        part_of = lambda i: f'FVCircle(fvname({i}))'
        text_of = lambda e: f'{e}.shape.label().upper()'
    else:
        top(g, 'object FVHolder {\n    var shape: String\n    var n: Int\n    init(i: Int) {\n'
               '        self.shape = fvname(i)\n        self.n = i\n    }\n}')
        part_of = lambda i: f'fvname({i})'
        text_of = lambda e: f'{e}.shape.upper()'
    W = {'elem': ['m[0] = FVHolder(8)', 'm[1] = FVHolder(9)'],
         'part': [f'm[0].shape = {part_of(8)}', f'm[1].shape = {part_of(9)}'],
         'plain': ['m[0].n = 8', 'm[1].n = 9']}[write]
    inner_t = {'fixed': '[FVHolder; 2]', 'bounded': '[FVHolder; <=4]', 'list': '[FVHolder]'}[inner]
    methods = ''
    if route == 'method':
        methods = '    func touch() {\n        fvset(self.inner.view_mut())\n    }\n'
    top(g, f'object FVRow {{\n    var inner: {inner_t}\n    init(i: Int) {{\n'
           f'        self.inner = [FVHolder(i), FVHolder(i + 1)]\n    }}\n{methods}}}')
    top(g, 'func fvset(m: ViewMut[FVHolder]) {\n' + '\n'.join('    ' + x for x in W) + '\n}')
    if route == 'relay':
        top(g, 'func fvrelay(m: ViewMut[FVHolder]) {\n    fvset(m)\n}')
    if route == 'relays':
        top(g, 'func fvrelay(m: ViewMut[FVHolder]) {\n    fvset(m.slice(0, 2))\n}')
    if route == 'back':
        top(g, 'func fvback(m: ViewMut[FVHolder]) -> ViewMut[FVHolder] {\n    return m\n}')
    if route == 'helper':
        top(g, 'func fvhelper(var r: FVRow) {\n    fvset(r.inner.view_mut())\n}')
    if outer == 'gfield':
        top(g, 'object FVBook {\n    var rows: [FVRow; 2]\n    init() {\n'
               '        self.rows = [FVRow(1), FVRow(3)]\n    }\n}')
    if outer.startswith('deep'):
        top(g, 'object FVTop {\n    var rows: [FVRow; 2]\n    init(i: Int) {\n'
               '        self.rows = [FVRow(i), FVRow(i + 2)]\n    }\n}')
    decl = {'fixed': 'var fvys: [FVRow; 2] = [FVRow(1), FVRow(3)]',
            'bounded': 'var fvys: [FVRow; <=4] = [FVRow(1), FVRow(3)]',
            'list': 'var fvys: [FVRow] = [FVRow(1), FVRow(3)]',
            'gfield': 'var fvbook = FVBook()',
            'deep': 'var fvys: [FVTop; 2] = [FVTop(1), FVTop(5)]',
            'deepin': 'var fvys: [FVTop; 2] = [FVTop(1), FVTop(5)]',
            'deeplist': 'var fvys: [FVTop] = [FVTop(1), FVTop(5)]',
            'nested': 'var fvys: [[FVRow; 2]; 2] = [[FVRow(1), FVRow(3)], [FVRow(5), FVRow(7)]]'}
    decl['global'], decl['gfixed'], decl['gbounded'] = decl['list'], decl['fixed'], decl['bounded']
    decl = decl[outer]
    twin = decl.replace('fvys', 'fvzs').replace('fvbook', 'fvbook2')
    b = Body()
    for x in (decl, twin):
        if glob:
            top(g, x)
        else:
            b.line(x)
    Y = 'fvzs' if near == 'other' else 'fvys'
    if outer == 'gfield':
        Y = 'fvbook2.rows' if near == 'other' else 'fvbook.rows'
    over = {'gfield': 'fvbook.rows', 'deepin': 'fvys[0].rows'}.get(outer, 'fvys')
    E = {'deep': f'{Y}[1].rows[0]', 'deeplist': f'{Y}[1].rows[0]', 'deepin': f'{Y}[0].rows[1]',
         'nested': f'{Y}[1][0]'}.get(outer, f'{Y}[1]')
    V = f'{E}.inner.view_mut()'
    call = {'named': [f'fvset({V})'], 'relay': [f'fvrelay({V})'], 'relays': [f'fvrelay({V})'],
            'slice': [f'fvset({V}.slice(0, 2))'], 'val': [f'val m = {V}', 'fvset(m)'],
            'back': [f'fvset(fvback({V}))'], 'helper': [f'fvhelper({E})'],
            'method': [f'{E}.touch()'],
            'lambda': [f'val fvf = func() {{\n    fvset({V})\n}}', 'fvf()'],
            'body': [f'val m = {V}'] + W,
            'direct': [x.replace('m[', f'{E}.inner[') for x in W]}[route]
    tail = {'deep': '.rows[0].inner[0]', 'deeplist': '.rows[0].inner[0]',
            'nested': '[0].inner[0]'}.get(outer, '.inner[0]')

    def read(v):
        e = v + tail
        return f'println("{{{e}.n}}")' if near == 'plain' else f'println({text_of(e)})'

    if near == 'index':
        b.open(f'for i in range({over}.len())')
        for x in call:
            b.line(x)
        b.line(read(f'{over}[i]'))
        b.close()
    else:
        b.open(f'for s in {over}.view()' if overview else f'for s in {over}')
        if near != 'after':
            for x in call:
                b.line(x)
        b.line(read('s'))
        b.close()
        if near == 'after':
            for x in call:
                b.line(x)
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'always' if route in ('body', 'direct') else 'checker'
    grows = outer in ('list', 'global', 'deeplist')
    # Over a growable list the variable is kept for the round (#2287).
    g.kept = grows
    g.stale_only = not grows
    g.view_loop = False
    return b


def area_elemview(g):
    """`elemwrite` with a view (#2204): see area_elemwrite."""
    return area_elemwrite(g, view=True)


def area_handlerecv(g):
    """A method called through a `shared` handle that lies in an element of a
    list, which the function value it is given changes (#3285).

    `root` is where the list is (`global`, `local`, `self`), `shape` where
    the handle is in it (a field of the element, the element itself, an
    element of an inner list). The near misses are exact: the method reads
    its receiver, the handle is the receiver, and the list grows, is cleared,
    loses its last element or has the handle replaced under it. A break makes
    the same call with a receiver or an argument the element keeps: a method
    that changes its receiver, a part of the object, a value in the element
    as the receiver or as an argument, an object with a `nocopy` part. The
    list is then cleared or loses the element, which stops the program (the
    part has a `drop` block: without one it would be lent as a copy)."""
    g.family = 'handlerecv'
    safe = g.chance(0.5)
    root = g.pick('global', 'global', 'local', 'self')
    shape = g.pick('field', 'field', 'elem', 'inner')
    if safe:
        kind = g.pick('plain', 'plain', 'number', 'variable')
        how = g.pick('grow', 'clear', 'pop', 'replace')
    else:
        kinds = ['poke', 'part', 'nocopy']
        if shape == 'field':
            kinds += ['value', 'arg', 'arg']
        kind = g.pick(*kinds)
        how = g.pick('clear', 'pop')
    soa = shape == 'field' and root == 'global' and g.chance(0.4)
    g.tops.append('nocopy object HCon {\n    var k: Int\n    init(k: Int) { self.k = k }\n'
                  '    drop { println("con {self.k}") }\n}')
    g.tops.append('object HPart {\n    var s: String\n    init(k: Int) { self.s = '
                  '"part number {k}, long enough for the heap" }\n'
                  '    drop { println("part") }\n'
                  '    readonly func look(f: func() -> Void) -> Int {\n        f()\n'
                  '        return self.s.len()\n    }\n}')
    con = '    var c: HCon\n' if kind == 'nocopy' else ''
    con_init = '        self.c = HCon(k)\n' if kind == 'nocopy' else ''
    g.tops.append(f'object HRes {{\n    var p: HPart\n    var n: Int\n{con}    init(k: Int) {{\n'
                  f'        self.p = HPart(k)\n        self.n = k\n{con_init}    }}\n'
                  '    readonly func peek(f: func() -> Void) -> Int {\n        f()\n'
                  '        return self.n + self.p.s.len()\n    }\n'
                  '    readonly func num(k: Int, f: func() -> Void) -> Int {\n        f()\n'
                  '        return self.p.s.len() + k\n    }\n'
                  '    readonly func with(q: HPart, f: func() -> Void) -> Int {\n        f()\n'
                  '        return self.p.s.len() + q.s.len()\n    }\n'
                  '    func poke(f: func() -> Void) -> Int {\n        f()\n        self.n += 1\n'
                  '        return self.n\n    }\n}')
    g.tops.append('object HSlot {\n    var h: shared HRes\n    var a: HPart\n    init(k: Int) {\n'
                  '        self.h = shared HRes(k)\n        self.a = HPart(k + 5)\n    }\n}')
    typ = {'field': 'HSlot', 'elem': 'shared HRes', 'inner': '[shared HRes]'}[shape]

    def elem(k):
        return {'field': f'HSlot({k})', 'elem': f'shared HRes({k})',
                'inner': f'[shared HRes({k})]'}[shape]

    xs = {'global': 'hg', 'self': 'self.hs'}.get(root, 'hs')
    at = {'field': f'{xs}[1].h', 'elem': f'{xs}[1]', 'inner': f'{xs}[1][0]'}[shape]
    change = {'grow': f'for hk in range(20) {{ {xs}.push({elem("50 + hk")}) }}',
              'clear': f'{xs}.clear()', 'pop': f'val gone = {xs}.pop()',
              'replace': f'{at} = shared HRes(9)'}[how]
    if root == 'global' and g.chance(0.5):
        g.tops.append(f'func hchange() {{ {change} }}')
        f = 'hchange'
    else:
        f = f'func() {{ {change} }}'
    call = {'plain': f'{at}.peek({f})', 'number': f'{at}.num(3, {f})',
            'variable': f'{at}.with(hq, {f})', 'poke': f'{at}.poke({f})',
            'part': f'{at}.p.look({f})', 'nocopy': f'{at}.peek({f})',
            'value': f'{xs}[1].a.look({f})', 'arg': f'{at}.with({xs}[1].a, {f})'}[kind]
    code = (['val hq = HPart(3)'] if kind == 'variable' else []) + \
        [f'val hn = {call}', f'println("{{hn}} {{{xs}.len()}}")']
    full = f'[{elem(1)}, {elem(2)}]'
    b = Body()
    if root == 'self':
        g.tops.append(f'object HDesk {{\n    var hs: [{typ}]\n    init() {{ self.hs = {full} }}\n'
                      '    func run() {\n' + ''.join(f'        {x}\n' for x in code) + '    }\n}')
        code = ['var hd = HDesk()', 'hd.run()']
    elif root == 'global':
        g.tops.append(f'var hg: [{typ}{", layout: soa" if soa else ""}] = []')
        code = [f'hg.push({elem(1)})', f'hg.push({elem(2)})'] + code
    else:
        code = [f'var hs: [{typ}] = {full}'] + code
    for x in code:
        b.line(x)
    b.line('println("done")')
    g.tag(root, shape, 'soa' if soa else 'rows', kind, how)
    g.safe = safe
    g.must = False
    return b


def area_hcopy(g):
    """A local copy of a global handle (#1769).

    `val k = hh` with `hh` a global `var` that holds a `shared HG`: `k`
    names the object `hh` names until `hh` is assigned. `side` says which
    name the loop is over (`copy`: `k.xs`, changed through `hh`; `global`:
    `hh.xs`, changed through `k`), `via` where the change is written (in
    the loop, in a function it calls, in a lambda given to a function that
    runs it), `where` the function that has the copy and the loop:

      body    the scenario
      callee  a function the scenario calls
      walk    the scenario copies and gives the copy to `hwalk`, which
              loops over the list behind its parameter and changes it
              through `hh`
      each    `heach(f)` copies, loops over the list behind the copy and
              runs `f`, which changes it through `hh`

    A break aborts at the list's run-time check. Near misses (`g.safe`),
    which are exact: `hh` is assigned between the copy and the loop
    (`repoint`: itself, in a function, through a `var` parameter, in a
    lambda a callee runs, through a `val` bound to the function), the copy
    is of a new object (`fresh`), the other list is changed (`other`), the
    change comes after the loop (`after`). Breaks that are followed since
    #1826: `hh` is assigned after the loop in the same block
    (`late_assign`), a lambda mentions the copy (`lambda_names_copy`), the
    loop runs a function parameter (`fn_param`). One the rule does not
    follow (area_gap, `global_handle_copy`): the handle is read out of a
    field of a global (`field_handle`)."""
    g.family = 'hcopy'
    where = g.pick('body', 'body', 'body', 'callee', 'callee', 'walk', 'walk', 'each')
    copy = g.pick('one', 'one', 'chain')
    op = g.pick('clear', 'pop', 'replace')
    if where == 'each':
        near = g.pick(None, 'other')
        side, via, gap = 'copy', 'param', None
    else:
        near = g.pick(None, None, None, None, 'other', 'after', 'repoint', 'repoint', 'fresh')
        side = 'copy' if where == 'walk' else g.pick('copy', 'copy', 'global')
        via = g.pick('direct', 'call', 'lambda')
        gap = g.pick(None, None, None, None, None, 'late', 'field') if near is None else None
    glob = 'hbox.h' if gap == 'field' else 'hh'
    held, target = ('k', glob) if side == 'copy' else (glob, 'k')
    if where == 'walk':
        held = 'a'
    field = 'quiet' if near == 'other' else 'xs'

    def change_of(t):
        if op == 'replace':
            return f'{t}.{field} = []'
        # a near miss runs to its end: a list may be popped more often than
        # it has elements
        return f'{t}.{field}.{"clear" if op == "pop" and near else op}()'

    g.tops.append('object HG {\n    var xs: [Int]\n    var quiet: [Int]\n    init() {\n'
                  '        self.xs = [1, 2, 3]\n        self.quiet = [4, 5, 6]\n    }\n}')
    if gap == 'field':
        g.tops.append('object HBox {\n    var h: shared HG\n    init() {\n'
                      '        self.h = shared HG()\n    }\n}\nvar hbox: HBox = HBox()')
    else:
        g.tops.append('var hh: shared HG = shared HG()')
    g.tops.append('func heat(n: Int) {\n}')
    g.tops.append('func hrun(f: func() -> Void) {\n    f()\n}')

    tags = [where, copy, side, via, op, near or 'breaks']
    if via == 'direct':
        change = change_of(target)
    elif via == 'lambda':
        change = 'hrun(func() {\n    ' + change_of(target) + '\n})'
        if target == 'k':
            tags.append('lambda_names_copy')
    elif via == 'param':
        change = 'f(x)'
        g.tops.append('func hchange_it(x: Int) {\n    ' + change_of(glob) + '\n}')
        tags.append('fn_param')
    elif target == 'k':
        change = 'hchange_of(k)'
        g.tops.append('func hchange_of(a: shared HG) {\n    ' + change_of('a') + '\n}')
    else:
        change = 'hchange()'
        g.tops.append('func hchange() {\n    ' + change_of(glob) + '\n}')
    if gap == 'late':
        tags.append('late_assign')
    if gap == 'field':
        tags.append('field_handle')

    # the statements: the copy, an assignment of the global for a near
    # miss, the loop (or the call that runs it), what comes after
    before, stmts = [], []
    if near == 'fresh':
        stmts.append('val k = shared HG()')
    elif copy == 'chain':
        stmts += [f'val k0 = {glob}', 'val k = k0']
    else:
        stmts.append(f'val k = {glob}')
    if near == 'repoint':
        how = g.pick('direct', 'call', 'var', 'lambda', 'bound')
        tags.append('re_' + how)
        if how in ('call', 'bound'):
            g.tops.append('func hrepoint() {\n    hh = shared HG()\n}')
        if how == 'direct':
            stmts.append('hh = shared HG()')
        elif how == 'call':
            stmts.append('hrepoint()')
        elif how == 'var':
            g.tops.append('func hset(var a: shared HG) {\n    a = shared HG()\n}')
            stmts.append('hset(hh)')
        elif how == 'lambda':
            stmts.append('hrun(func() {\n    hh = shared HG()\n})')
        else:
            before.append('val hf = hrepoint')
            stmts.append('hf()')
    loop = [f'for x in {held}.xs {{']
    if near != 'after':
        loop += ['    ' + x for x in change.split('\n')]
    loop += ['    heat(x)', '}']
    if near == 'after':
        loop += change.split('\n')
    if where == 'walk':
        g.tops.append('func hwalk(a: shared HG) {\n' + '\n'.join('    ' + x for x in loop) + '\n}')
        stmts.append('hwalk(k)')
    else:
        stmts += loop
    if gap == 'late':
        stmts.append('hh = shared HG()')
    stmts = before + stmts
    g.tag(*tags)

    b = Body()
    if where == 'callee':
        g.tops.append('func hwork() {\n' + '\n'.join('    ' + x for x in stmts) + '\n}')
        b.line('hwork()')
    elif where == 'each':
        g.tops.append('func heach(f: func(Int) -> Void) {\n' +
                      '\n'.join('    ' + x for x in stmts) + '\n}')
        b.line('heach(hchange_it)')
    else:
        for x in stmts:
            b.line(x)
    b.line(f'println("{{{glob}.xs.len()}}")')
    g.safe = near is not None
    g.must = False
    return b


def area_matchview(g):
    """A match arm that reads a payload in place after its subject was
    replaced (#1571).

    `payload` is what the arm binds: a list, an object with a list field, a
    nocopy object, a value of a recursive enum (all read where the subject
    keeps them), or a String, which is copied into the arm. `subject` is
    what the match is on: a local, a field of a local object, a field of
    the receiver, a global, a `var` parameter, an element of a list or a
    field of one. `op` is the change: the subject assigned, the object or
    the list around it replaced, the list cleared or popped. `depth` is
    where the change is written: the arm, a function, a function that calls
    it, a closure bound to a `val`, a lambda given to a function. `read` is
    how the arm reads the payload afterwards: directly, in a nested match,
    in the next round of a loop, as an operand of the call whose later
    operand makes the change (`operand`; a number read out of it there is a
    value before the change, `operandval`), by a callee that is given it,
    makes the change and reads its parameter (`lent`), through a pointer
    or a `View` made out of it (`ptr`, `viewof`), in a task started before
    the change (`task`).

    What is expected (`g.expect`):
      always   an error on every build: the check without a flag rejects it
      pinned   the list the subject is an element of is changed: accepted
               without a flag, E0377 with the checker, and the run stops at
               the pin of the list
      may      the twin of a `var` parameter is changed, which may be the
               same variable: E0377 with the checker, and the run, which
               gives two variables, goes to its end
      pinned_branch  the same change in a branch the run does not take:
               E0377 with the checker, and the run goes to its end
    Near misses (`g.safe`), which are exact and run to their end: the change
    is the last thing the arm does (`last`), the arm reads a copy it made
    first (`copy`) (both only when the change is not of a pinned list: the
    pin holds for the whole arm), the twin of the subject is changed (`other`), the change
    comes after the match (`after`), the change and the read are in two
    branches (`branch`), and a payload that is copied (`copied`)."""
    g.family = 'matchview'
    payload = g.pick('list', 'list', 'obj', 'nocopy', 'rec', 'str')
    subject = g.pick('local', 'local', 'objfield', 'self', 'global', 'varparam', 'elem', 'elem',
                     'elemfield')
    near = g.pick(None, None, None, 'last', 'copy', 'other', 'after', 'branch')
    if payload == 'str':
        near = 'copied'
    if payload in ('nocopy', 'rec') and near == 'copy':
        near = 'last'
    read = g.pick('direct', 'direct', 'nested', 'loop', 'operand', 'operandval', 'lent', 'ptr',
                  'viewof', 'task')
    if payload == 'rec' and read == 'nested':
        read = 'direct'
    if read == 'operand' and payload == 'nocopy':
        read = 'operandval'
    if read in ('lent', 'ptr', 'viewof', 'task'):
        # the payload given to a callee that makes the change and then reads
        # its parameter; a pointer or a `View` made out of it and read after
        # the change; a task that reads it while the arm makes the change
        fits = {'lent': payload in ('list', 'obj', 'rec') and
                        subject in ('global', 'self', 'local', 'objfield'),
                'ptr': payload in ('obj', 'nocopy'),
                'viewof': payload == 'list',
                'task': payload in ('list', 'obj')}[read]
        if not fits:
            read = 'direct'
        elif near in ('last', 'copy', 'branch'):
            near = None

    # the enum, a value of it with payload, one without, and how a view `v`
    # is read to a number
    if payload == 'list':
        g.tops.append('enum MBag {\n    Full([Int]),\n    Empty\n}')
        full, got = 'MBag.Full([1, 2, 3])', lambda v: f'{v}[0]'
    elif payload == 'obj':
        g.tops.append('object MJob {\n    val n: Int\n    val steps: [Int]\n}')
        g.tops.append('enum MBag {\n    Full(MJob),\n    Empty\n}')
        full, got = 'MBag.Full(MJob(1, [1, 2, 3]))', lambda v: f'{v}.steps[0]'
    elif payload == 'nocopy':
        g.tops.append('nocopy object MTok {\n    val n: Int\n    val steps: [Int]\n}')
        g.tops.append('enum MBag {\n    Full(MTok),\n    Empty\n}')
        full, got = 'MBag.Full(MTok(1, [1, 2, 3]))', lambda v: f'{v}.steps[0]'
    elif payload == 'rec':
        g.tops.append('enum MBag {\n    Full(MBag, Int),\n    Empty\n}')
        g.tops.append('func mdepth(b: MBag) -> Int {\n    match b {\n        MBag.Full(inner, n) -> return n + mdepth(inner)\n'
                      '        MBag.Empty -> return 1\n    }\n    return 0\n}')
        full, got = 'MBag.Full(MBag.Full(MBag.Empty, 2), 1)', lambda v: f'mdepth({v})'
    else:
        g.tops.append('enum MBag {\n    Full(String),\n    Empty\n}')
        g.tops.append('func mname(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
        full, got = 'MBag.Full(mname(1))', lambda v: f'{v}.len()'
    pattern = 'MBag.Full(v, k)' if payload == 'rec' else 'MBag.Full(v)'
    g.tops.append('func mbeat(n: Int) {\n}')
    g.tops.append('func mrun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('func mpair(a: Int, b: Int) -> Int {\n    return a + b\n}')
    ptype = {'list': '[Int]', 'obj': 'MJob', 'nocopy': 'MTok', 'rec': 'MBag', 'str': 'String'}[payload]
    if read == 'operand':
        g.tops.append(f'func mhold(xs: {ptype}, n: Int) -> Int {{\n    return {got("xs")} + n\n}}')
    b = Body()

    # the subject and its twin as the scenario names them, and the changes
    whole = None           # the object or the list the subject lies in
    if subject == 'local':
        b.line(f'var ms = {full}')
        b.line(f'var mq = {full}')
        subj, twin = 'ms', 'mq'
    elif subject == 'global':
        g.tops.append(f'var gms = {full}')
        g.tops.append(f'var gmq = {full}')
        subj, twin = 'gms', 'gmq'
    elif subject in ('objfield', 'self'):
        g.tops.append(f'object MHold {{\n    var s: MBag\n    var q: MBag\n    init() {{\n'
                      f'        self.s = {full}\n        self.q = {full}\n    }}\n}}')
        if subject == 'objfield':
            b.line('var mh = MHold()')
            subj, twin, whole = 'mh.s', 'mh.q', 'mh'
        else:
            subj, twin = 'self.s', 'self.q'
    elif subject == 'varparam':
        subj, twin = 'ms', 'mq'
    elif subject == 'elem':
        b.line('var mxs: [MBag] = []')
        b.line(f'mxs.push({full})')
        b.line('var mqs: [MBag] = []')
        b.line(f'mqs.push({full})')
        at = g.pick('[0]', '[0]', '.get(0)')
        subj, twin, whole = f'mxs{at}', 'mqs[0]', 'mxs'
    else:
        g.tops.append(f'object MRow {{\n    var s: MBag\n    init() {{\n        self.s = {full}\n    }}\n}}')
        b.line('var mrows: [MRow] = []')
        b.line('mrows.push(MRow())')
        b.line('var mquiet: [MRow] = []')
        b.line('mquiet.push(MRow())')
        subj, twin, whole = 'mrows[0].s', 'mquiet[0].s', 'mrows'

    ops = ['assign', 'assign']
    if subject == 'objfield':
        ops.append('whole')
    if subject in ('elem', 'elemfield'):
        ops += ['clear', 'pop', 'relist', 'clear']
    op = g.pick(*ops)
    if op == 'pop' and read == 'loop':
        op = 'clear'     # a second `pop` of a list of one stops the run by itself
    target = twin if near == 'other' else subj
    target = target.replace('.get(0)', '[0]')
    if op == 'assign':
        change = f'{target} = MBag.Empty'
    elif op == 'whole':
        change = 'mh = MHold()'
    else:
        lst = whole if near != 'other' else ('mqs' if subject == 'elem' else 'mquiet')
        change = f'{lst}.clear()' if op == 'clear' else f'{lst}.pop()' if op == 'pop' else f'{lst} = []'
    pinned = op in ('clear', 'pop', 'relist')
    if near == 'other' and op == 'whole':
        change = 'mh.q = MBag.Empty'

    # where the change is written
    local = subject in ('local', 'objfield', 'elem', 'elemfield', 'varparam')
    depths = ['body', 'body', 'closure', 'lambda'] if local else \
             ['body', 'body', 'callee', 'callee2', 'closure', 'lambda']
    if subject == 'varparam':
        # a closure may not capture a `var` parameter (E0271)
        depths = ['body', 'body', 'helper', 'helper']
        if read in ('operand', 'operandval'):
            read = 'direct'
    if subject in ('elem', 'elemfield'):
        # a closure bound to a `val` may not capture a local list (E0328)
        depths = ['body', 'body', 'lambda']
        if read in ('operand', 'operandval'):
            read = 'direct'
    depth = g.pick(*depths)
    if read in ('operand', 'operandval'):
        # the change is a later operand of the call that is given the view
        # (`operand`), or a number read out of it (`operandval`)
        depth = 'operand'
    if read in ('lent', 'ptr', 'viewof', 'task'):
        depth = 'body'
    if depth == 'helper' and (op != 'assign' or near == 'other'):
        depth = 'body'
    stmt = change
    if depth in ('callee', 'callee2'):
        if subject == 'self':
            method = f'    func mwork() {{\n        {change}\n    }}'
            if depth == 'callee2':
                method += '\n    func mwork2() {\n        self.mwork()\n    }'
            hold = next(i for i, t in enumerate(g.tops) if t.startswith('object MHold'))
            g.tops[hold] = g.tops[hold][:-1] + method + '\n}'
            stmt = 'self.mwork2()' if depth == 'callee2' else 'self.mwork()'
        else:
            g.tops.append(f'func mwork() {{\n    {change}\n}}')
            if depth == 'callee2':
                g.tops.append('func mwork2() {\n    mwork()\n}')
            stmt = 'mwork2()' if depth == 'callee2' else 'mwork()'
    elif depth == 'closure':
        stmt = 'mdo()'
    elif depth == 'lambda':
        stmt = f'mrun(func() {{\n    {change}\n}})'
    elif depth == 'helper':
        g.tops.append('func mreset(var x: MBag) {\n    x = MBag.Empty\n}')
        stmt = f'mreset({subj})'
    elif depth == 'operand':
        if subject == 'self':
            hold = next(i for i, t in enumerate(g.tops) if t.startswith('object MHold'))
            g.tops[hold] = g.tops[hold][:-1] + f'    func mchange() -> Int {{\n        {change}\n        return 1\n    }}\n}}'
            stmt = None
        elif local:
            stmt = None
        else:
            g.tops.append(f'func mchange() -> Int {{\n    {change}\n    return 1\n}}')
            stmt = None

    g.tag(payload, subject, op, depth, read, near or 'breaks')
    lines = Body(b.depth)
    if depth == 'closure':
        lines.line(f'val mdo = func() {{\n    {change}\n}}')
    if depth == 'operand' and local:
        lines.line(f'val mchange = func() -> Int {{\n    {change}\n    return 1\n}}')
    lines.open(f'match {subj}')
    lines.open(f'{pattern} ->')
    use = got('v')
    call_change = 'self.mchange()' if subject == 'self' else 'mchange()'
    if near == 'copy':
        lines.line('val kept = v.copy()')
        use = got('kept')
    if read in ('lent', 'ptr', 'viewof', 'task'):
        if read == 'lent':
            eat = f'{change}\n    return {got("xs")}'
            if subject == 'global':
                g.tops.append(f'func meat(xs: {ptype}) -> Int {{\n    {eat}\n}}')
            elif subject == 'self':
                hold = next(i for i, t in enumerate(g.tops) if t.startswith('object MHold'))
                g.tops[hold] = g.tops[hold][:-1] + f'    func meat(xs: {ptype}) -> Int {{\n    {eat}\n    }}\n}}'
            else:
                lines.lines.insert(0, f'val meat = func(xs: {ptype}) -> Int {{\n    {eat}\n}}')
            call = 'self.meat(v)' if subject == 'self' else 'meat(v)'
            lines.line(f'mbeat({use})' if near == 'after' else f'mbeat({call})')
        elif read == 'ptr':
            lines.line(f'val mp: *{ptype} = v')
            if near != 'after':
                lines.line(stmt)
            lines.line('mbeat(mp.steps[0])')
        elif read == 'viewof':
            lines.line('val mw = v.view()')
            if near != 'after':
                lines.line(stmt)
            lines.line('mbeat(mw[0])')
        else:
            lines.line(f'val mt = spawn("mt") {{\n    mbeat({use})\n}}')
            if near != 'after':
                lines.line(stmt)
            lines.line('await mt')
    elif depth == 'operand':
        if near == 'last':
            lines.line(f'mbeat(mpair({call_change}, 1))')
        elif near == 'after':
            lines.line(f'mbeat({use})')
        elif near == 'branch':
            lines.open('if g_flip() == 0')
            lines.line(f'mbeat({call_change})')
            lines.close(' else {')
            lines.depth += 1
            lines.line(f'mbeat({use})')
            lines.close()
        elif read == 'operand':
            lines.line(f'mbeat(mhold({"kept" if near == "copy" else "v"}, {call_change}))')
        else:
            lines.line(f'mbeat(mpair({use}, {call_change}))')
    elif near == 'last':
        lines.line(f'mbeat({use})')
        lines.line(stmt)
    elif near == 'after':
        lines.line(f'mbeat({use})')
    elif near == 'branch':
        lines.open('if g_flip() == 0')
        lines.line(stmt)
        lines.close(' else {')
        lines.depth += 1
        lines.line(f'mbeat({use})')
        lines.close()
    elif read == 'nested' and payload in ('obj', 'nocopy', 'list', 'str') and near != 'copy':
        lines.line(stmt)
        lines.open(f'match {twin.replace(".get(0)", "[0]")}' if near == 'other' and False else 'match mprobe()')
        lines.line(f'MBag.Full(w{", k2" if payload == "rec" else ""}) -> mbeat({use})')
        lines.line(f'MBag.Empty -> mbeat({use})')
        lines.close()
        g.tops.append(f'func mprobe() -> MBag {{\n    return MBag.Empty\n}}')
    elif read == 'loop':
        lines.line('var mi = 0')
        lines.open('while mi < 2')
        lines.line(f'mbeat({use})')
        lines.line(stmt)
        lines.line('mi += 1')
        lines.close()
    else:
        lines.line(stmt)
        lines.line(f'mbeat({use})')
    lines.close()
    lines.line('MBag.Empty -> mbeat(0)')
    lines.close()
    if near == 'after':
        lines.line(f'mbeat({call_change})' if depth == 'operand' else stmt)
    if near == 'branch':
        g.tops.append('var g_flips = 0\nfunc g_flip() -> Int {\n    g_flips += 1\n    return g_flips % 2\n}')

    # the scenario runs in a method of the object, or in a function that
    # takes the subject by reference
    if subject == 'self':
        at = next(i for i, t in enumerate(g.tops) if t.startswith('object MHold'))
        body = '\n'.join('    ' + x for x in lines.lines)
        scene = f'    func mscene() {{\n{body}\n    }}\n'
        g.tops[at] = g.tops[at][:-1] + scene + '}'
        b.line('var mh = MHold()')
        b.line('mh.mscene()')
    elif subject == 'varparam':
        body = '\n'.join(lines.lines)
        g.tops.append(f'func mscene(var ms: MBag, var mq: MBag) {{\n{body}\n}}')
        b.line(f'var ma = {full}')
        b.line(f'var mb = {full}')
        b.line('mscene(ma, mb)')
    else:
        b.lines.extend(lines.lines)
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    # A list is pinned for the whole of an arm that views the payload, as
    # it is for the body of a `for` loop: a change of it there is E0377
    # with the checker and stops the run, whether or not the arm reads the
    # payload afterwards (`last`, `copy`). In one of two branches the
    # checker still rejects it and the run does not reach it.
    if read == 'operandval' and near is None:
        # a number read out of the payload before the change is a value
        g.safe = not pinned
        g.expect = 'pinned' if pinned else 'safe'
    elif pinned and near in ('last', 'copy'):
        g.safe = False
        g.expect = 'pinned'
    elif pinned and near == 'branch':
        g.expect = 'pinned_branch'
    elif subject == 'varparam' and near == 'other':
        # two `var` parameters may be given the same variable: the checker
        # takes the twin for the subject, and this run gives it two
        g.expect = 'may'
    else:
        g.expect = 'safe' if g.safe else 'pinned' if pinned else 'always'
    return b


def area_matchheld(g):
    """A match arm that reads a payload in place while its subject is
    replaced by code the arm cannot see into (#1994): a default build
    accepts the program, and the generated code holds the place of the
    subject for the arm, so the release of the replaced value waits for the
    end of the arm.

    `payload` is what the arm binds and reads in place: a list, an object
    with a list, a nocopy object, an interface value, a value of a
    recursive enum. `route` is how the subject is reached and replaced:

      handle2   a field behind a handle, replaced through a second handle
      handle1   the same, through the handle the match reads through
      vartwin   a `var` parameter, replaced through another `var`
                parameter that is given the same variable
      fnparam   a global, replaced by a function value the arm runs
      fnfield   a field behind a handle, replaced by a closure kept in a
                field of another object
      boxed     a local a closure shares, replaced by that closure
      selfmeth  a field of the receiver, replaced by a function value
      holder    the object the subject is a field of is replaced through
                a second handle
      elem      an element of a global list (`xs[0]` or `xs.get(0)`),
                assigned where it is by a function value
      fixed     the same for an array of fixed size

    `op` is what the place holds afterwards (`empty`, `refill`), `how` is
    the arm: it reads after the change (`direct`), after two changes
    (`twice`), returns the payload's number (`ret`), runs in a loop of
    three rounds (`loop`), leaves the loop by `break` (`brk`), matches the
    same place again after the change (`nest`).

    Every program checks what it reads against what the arm matched (a
    wrong number stops the run at an index out of range), and the test
    runs it under valgrind (PF_BORROW_MEMCHECK): a read of freed memory, a
    leak of the parked value and a wrong value all fail. Near misses
    (`g.safe`): the change is of another variable or object (`other`),
    comes after the match (`after`), or is the last thing the arm does
    (`last`)."""
    g.family = 'matchheld'
    payload = g.pick('list', 'list', 'obj', 'nocopy', 'iface', 'rec')
    route = g.pick('handle2', 'handle1', 'vartwin', 'fnparam', 'fnfield', 'boxed', 'selfmeth',
                   'holder', 'elem', 'fixed')
    op = g.pick('empty', 'refill')
    how = g.pick('direct', 'direct', 'twice', 'ret', 'loop', 'brk', 'nest')
    near = g.pick(None, None, None, None, 'other', 'after', 'last')
    if near == 'other' and route not in ('handle2', 'vartwin', 'fnparam', 'elem'):
        near = None
    if near in ('after', 'last') and how in ('ret', 'loop', 'brk', 'nest', 'twice'):
        how = 'direct'

    if payload == 'list':
        full = lambda k: f'MBag.Full([{k}, 2, 3])'
        got = lambda v: f'{v}[0]'
    elif payload == 'obj':
        g.tops.append('object MJob {\n    val n: Int\n    val steps: [Int]\n}')
        full = lambda k: f'MBag.Full(MJob(1, [{k}, 2, 3]))'
        got = lambda v: f'{v}.steps[0]'
    elif payload == 'nocopy':
        g.tops.append('nocopy object MTok {\n    val n: Int\n    val steps: [Int]\n}')
        full = lambda k: f'MBag.Full(MTok(1, [{k}, 2, 3]))'
        got = lambda v: f'{v}.steps[0]'
    elif payload == 'iface':
        g.tops.append('interface MShow {\n    readonly func first() -> Int\n}')
        g.tops.append('object MLab impl MShow {\n    val n: Int\n    val parts: [Int]\n'
                      '    readonly func first() -> Int { return self.parts[0] }\n}')
        full = lambda k: f'MBag.Full(MLab(1, [{k}, 2, 3]))'
        got = lambda v: f'{v}.first()'
    else:
        full = lambda k: f'MBag.Full(MBag.Full(MBag.Empty, {k}), 7)'
        got = lambda v: f'mdepth({v})'
    ptype = {'list': '[Int]', 'obj': 'MJob', 'nocopy': 'MTok', 'iface': 'MShow',
             'rec': 'MBag, Int'}[payload]
    g.tops.append(f'enum MBag {{\n    Full({ptype}),\n    Empty\n}}')
    if payload == 'rec':
        g.tops.append('func mdepth(b: MBag) -> Int {\n    match b {\n'
                      '        MBag.Full(inner, n) -> return n + mdepth(inner)\n'
                      '        MBag.Empty -> return 0\n    }\n    return 0\n}')
    pat = lambda v: f'MBag.Full({v}, {v}n)' if payload == 'rec' else f'MBag.Full({v})'
    g.tops.append('var mnone: [Int] = []')
    g.tops.append('func mbeat(n: Int, want: Int) {\n    if n != want {\n        println("{mnone[5]}")\n    }\n}')
    g.tops.append('func mrun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('func mquiet() {\n    mbeat(0, 0)\n}')
    fresh = 'MBag.Empty' if op == 'empty' else full(50)
    later = None if op == 'empty' else 50      # what the place holds after the change
    hold = ('object MHold {\n    var s: MBag\n    init() {\n'
            f'        self.s = {full(1)}\n    }}\n}}')
    b = Body()
    params, subj, change, call, pre = '', None, None, None, []

    if route in ('handle2', 'handle1'):
        g.tops.append(hold)
        g.tops.append(f'func mwipe(h: shared MHold) {{\n    h.s = {fresh}\n}}')
        params, subj, change = 'a: shared MHold, c: shared MHold', 'a.s', 'mwipe(c)'
        b.line('val mh = shared MHold()')
        b.line('val mk = shared MHold()' if near == 'other' else 'val mk = mh')
        call = 'mscene(mh, mh)' if route == 'handle1' else 'mscene(mh, mk)'
    elif route == 'vartwin':
        params, subj, change = 'var ms: MBag, var mq: MBag', 'ms', f'mq = {fresh}'
        b.line(f'var ma = {full(1)}')
        b.line(f'var mb = {full(1)}')
        call = 'mscene(ma, mb)' if near == 'other' else 'mscene(ma, ma)'
    elif route == 'fnparam':
        g.tops.append(f'var gms = {full(1)}')
        g.tops.append(f'func mchange() {{\n    gms = {fresh}\n}}')
        params, subj, change = 'f: func() -> Void', 'gms', 'f()'
        call = 'mscene(mquiet)' if near == 'other' else 'mscene(mchange)'
    elif route == 'fnfield':
        g.tops.append(hold)
        g.tops.append('object MRun {\n    val f: func() -> Void\n}')
        params, subj, change = 'a: shared MHold, r: MRun', 'a.s', 'r.f()'
        b.line('val mh = shared MHold()')
        b.line(f'val mr = MRun(func() {{\n    mh.s = {fresh}\n}})')
        call = 'mscene(mh, mr)'
    elif route == 'boxed':
        params, subj, change = '', 'ms', 'mrun(mf)'
        pre = [f'var ms = {full(1)}', f'val mf = func() {{\n    ms = {fresh}\n}}']
        call = 'mscene()'
    elif route == 'selfmeth':
        params, subj, change = 'f: func() -> Void', 'self.s', 'f()'
        b.line('var mh = MHold()')
        call = f'mh.mscene(func() {{\n    mh.s = {fresh}\n}})'
    elif route == 'holder':
        g.tops.append(hold)
        g.tops.append('object MTop {\n    var h: MHold\n    init() {\n        self.h = MHold()\n    }\n}')
        g.tops.append('func mswap(t: shared MTop) {\n    t.h = MHold()\n}')
        params, subj, change = 'a: shared MTop, c: shared MTop', 'a.h.s', 'mswap(c)'
        b.line('val mt = shared MTop()')
        b.line('val mk = mt')
        call = 'mscene(mt, mk)'
        later = 1
    else:
        if route == 'elem':
            g.tops.append('var gxs: [MBag] = []')
            b.line(f'gxs.push({full(1)})')
            b.line(f'gxs.push({full(2)})')
        else:
            g.tops.append(f'var gxs: [MBag; 2] = [{full(1)}, {full(2)}]')
        g.tops.append(f'func mchange() {{\n    gxs[0] = {fresh}\n}}')
        params, subj, change = 'f: func() -> Void', g.pick('gxs[0]', 'gxs[0]', 'gxs.get(0)'), 'f()'
        call = 'mscene(mquiet)' if near == 'other' else 'mscene(mchange)'
    changed = near != 'other'       # the place holds `later` after `change`

    g.tag(payload, route, op, how, near or 'breaks')
    L = Body(1 if route != 'selfmeth' else 2)
    for x in pre:
        L.line(x)
    L.line('var mwant = 1')
    L.line('var mhits = 0')
    hits = 1
    def arm(body_lines):
        L.open(f'match {subj}')
        L.open(f'{pat("v")} ->')
        L.line('mhits += 1')
        for x in body_lines:
            L.line(x)
        L.close()
        L.line('MBag.Empty -> mbeat(0, 0)')
        L.close()
    read = f'mbeat({got("v")}, mwant)'
    if near == 'after':
        arm([read])
        L.line(change)
    elif near == 'last':
        arm([read, change])
    elif how == 'direct':
        arm([change, read])
    elif how == 'twice':
        arm([change, read, change, read])
    elif how == 'ret':
        arm([change, f'return {got("v")}'])
    elif how in ('loop', 'brk'):
        L.line('var mi = 0')
        L.open('while mi < 3')
        body = [change, read]
        if changed and later is not None:
            body.append(f'mwant = {later}')
        if how == 'brk':
            body += ['if mi == 1 {', '    break', '}']
        arm(body)
        L.line('mi += 1')
        L.close()
        rounds = 2 if how == 'brk' else 3
        hits = rounds if (not changed or later is not None) else 1
    else:
        L.open(f'match {subj}')
        L.open(f'{pat("v")} ->')
        L.line('mhits += 1')
        L.line(change)
        L.open(f'match {subj}')
        L.open(f'{pat("w")} ->')
        L.line('mhits += 1')
        L.line(f'mbeat({got("w")}, {later if changed and later is not None else 1})')
        L.close()
        L.line('MBag.Empty -> mbeat(0, 0)')
        L.close()
        L.line(read)
        L.close()
        L.line('MBag.Empty -> mbeat(0, 0)')
        L.close()
        hits = 2 if (not changed or later is not None) else 1
    L.line(f'mbeat(mhits, {hits})')
    L.line('return 0')
    body = '\n'.join(L.lines)
    if route == 'selfmeth':
        g.tops.append(hold[:-1] + f'    func mscene({params}) -> Int {{\n{body}\n    }}\n}}')
    else:
        g.tops.append(f'func mscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'mbeat({call}, {1 if how == "ret" else 0})')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    return b


def area_matchmoved(g, forced=None):
    """A match arm that reads a payload in place while the element it
    matched changes places inside its list, or is released from another
    address than its own (#2020). A default build accepts the program, and
    the hold of the subject follows the value.

    `box` is what keeps the elements: a list (`list`), an array of fixed
    size (`fixed`), a bounded vector (`bounded`), a list of objects that
    keep the enum in a field (`field`), the same kept in columns (`soa`).
    `move` is what the function value the arm runs does: `reverse()` and an
    assignment of the index the matched value went to (`reverse`),
    `reverse()` twice and an assignment of the index it is back at
    (`twice`), an assignment alone (`assign`: of the whole element for
    `field` and `soa`, which a list kept in columns releases from a copy
    put together out of the columns). `subject` is how the arm names the
    element: `xs[i]`, `xs.get(i)`, `xs.get(<computed>)`, whose index is
    evaluated once and counted, or the variable of a `for` loop over the
    list. `how` is the arm: it reads after the change (`direct`), returns
    the payload's number (`ret`), matches the same place again and reads
    what is there by then (`nest`).

    Every program checks what it reads (a wrong number stops the run at an
    index out of range) and runs under valgrind. Near misses (`g.safe`):
    the function value changes nothing (`other`), or the change is the
    last thing the arm does (`last`).

    For the variable of a `for` loop, `where` is the loop (#2261): over the
    global, in a method over a field of its receiver, over a view the
    function is given, over a view of the global. With the checker the call
    that gives the function value to the function that loops is E0377 in
    each, for a list, an array of fixed size and a bounded vector alike. The
    round of a loop over a view holds the subject where it is in the view
    (#2759), so a default build runs to its end as over the list."""
    g.family = 'matchheld'
    payload = g.pick('list', 'list', 'obj', 'rec')
    box = g.pick('list', 'list', 'fixed', 'bounded', 'field', 'soa')
    move = g.pick('reverse', 'reverse', 'twice', 'assign')
    subject = g.pick('index', 'get', 'computed', 'computed', 'for')
    op = g.pick('empty', 'refill')
    how = g.pick('direct', 'direct', 'ret', 'nest')
    near = g.pick(None, None, None, None, 'other', 'last')
    n = g.pick(2, 3)
    i = g.rng.randrange(n)
    if forced:
        # area_matchslice: every program loops, over a slice of a view of
        # the global made in the loop header; what was drawn stays drawn
        subject = 'for'
        box = 'list' if box in ('field', 'soa') else box
    if near == 'last' or subject == 'for':
        how = 'direct' if how == 'nest' else how
    if near == 'last' and how == 'ret':
        how = 'direct'

    if payload == 'list':
        full = lambda k: f'MBag.Full([{k}, 2, 3])'
        got = lambda v: f'{v}[0]'
    elif payload == 'obj':
        g.tops.append('object MJob {\n    val n: Int\n    val steps: [Int]\n}')
        full = lambda k: f'MBag.Full(MJob(1, [{k}, 2, 3]))'
        got = lambda v: f'{v}.steps[0]'
    else:
        full = lambda k: f'MBag.Full(MBag.Full(MBag.Empty, {k}), 7)'
        got = lambda v: f'mdepth({v})'
    ptype = {'list': '[Int]', 'obj': 'MJob', 'rec': 'MBag, Int'}[payload]
    g.tops.append(f'enum MBag {{\n    Full({ptype}),\n    Empty\n}}')
    if payload == 'rec':
        g.tops.append('func mdepth(b: MBag) -> Int {\n    match b {\n'
                      '        MBag.Full(inner, n) -> return n + mdepth(inner)\n'
                      '        MBag.Empty -> return 0\n    }\n    return 0\n}')
    pat = lambda v: f'MBag.Full({v}, {v}n)' if payload == 'rec' else f'MBag.Full({v})'
    g.tops.append('var mnone: [Int] = []')
    g.tops.append('func mbeat(n: Int, want: Int) {\n    if n != want {\n        println("{mnone[5]}")\n    }\n}')
    g.tops.append('func mquiet() {\n    mbeat(0, 0)\n}')
    g.tops.append('var mcalls = 0\nfunc mzero() -> Int {\n    mcalls += 1\n    return 0\n}')

    # the elements hold 1 .. n; the place written by the change holds 50,
    # or nothing
    part = box in ('field', 'soa')
    if part:
        g.tops.append('object MShelf {\n    var s: MBag\n    var n: Int\n    init(k: Int) {\n'
                      f'        self.s = {full("k")}\n        self.n = k\n    }}\n}}')
        items = ', '.join(f'MShelf({k + 1})' for k in range(n))
        g.tops.append(f'var gxs: [MShelf{", layout: soa" if box == "soa" else ""}] = [{items}]')
    else:
        items = ', '.join(full(k + 1) for k in range(n))
        kind = {'list': '[MBag]', 'fixed': f'[MBag; {n}]', 'bounded': '[MBag; <=4]'}[box]
        g.tops.append(f'var gxs: {kind} = [{items}]')
    whole = part and g.pick(True, False)      # the element, or its field
    fresh = 'MBag.Empty' if op == 'empty' else full(50)
    if whole:
        g.tops.append('func mfresh() -> MShelf {\n    var e = MShelf(50)\n'
                      + ('    e.s = MBag.Empty\n' if op == 'empty' else '') + '    return e\n}')
    j = n - 1 - i if move == 'reverse' else i     # where the matched value is when it is assigned
    store = f'gxs[{j}] = mfresh()' if whole else f'gxs[{j}]{".s" if part else ""} = {fresh}'
    turns = {'reverse': ['gxs.reverse()'], 'twice': ['gxs.reverse()', 'gxs.reverse()'], 'assign': []}[move]
    g.tops.append('func mchange() {\n' + ''.join(f'    {x}\n' for x in turns) + f'    {store}\n}}')
    # what the subject's index holds after the change, None for nothing
    if near == 'other':
        after = i + 1
    elif move == 'reverse' and j != i:
        after = n - i
    else:
        after = None if op == 'empty' else 50

    tail = '.s' if part else ''
    at = {'index': f'gxs[{i}]', 'get': f'gxs.get({i})',
          'computed': f'gxs.get(mzero() + {i})', 'for': 'e'}[subject] + tail
    # Where the loop of `subject == 'for'` is (#2261): over the global
    # (`global`), in a method over a field of its receiver (`method`), over
    # a view the function is given (`viewparam`), over a view of the
    # global (`viewglobal`) or over a slice of one (`sliceglobal`). Drawn from a copy of the stream, so the
    # programs of the seeds are the ones they were before it was drawn.
    side = random.Random()
    side.setstate(g.rng.getstate())
    where = side.choice(('global', 'global', 'method', 'viewparam', 'viewglobal'))
    # Half of the loops over a view of the global are over a slice of it
    # made in the loop header (`sliceglobal`, #2357): for a list that is
    # the loop over the list from the one bound to the other, so its round
    # holds the subject; for an array of fixed size or a bounded vector it
    # is a loop over a view. Drawn from the same copy.
    if where == 'viewglobal' and side.choice((False, True)):
        where = 'sliceglobal'
    if subject != 'for' or part:
        where = 'global'
    if forced:
        where = forced
    # the slice, with bounds that only read (the whole view: the round of
    # the subject is counted from the first element)
    sliced = side.choice(('gxs.view().slice(0, gxs.len())', f'gxs.view().slice(0, {n})',
                          'gxs.view_mut().slice(0, gxs.len()).as_view()',
                          f'gxs.view().slice({n} - gxs.len(), gxs.len() - 1 + 1)'))
    g.tag(payload, box, move, subject, op, how, near or 'breaks', n, i)
    if where != 'global':
        g.tag(where)
    L = Body(1)
    L.line('var mhits = 0')
    change = 'f()'
    read = f'mbeat({got("v")}, {i + 1})'
    if near == 'last':
        body = [read, change]
    elif how == 'ret':
        body = [change, f'return {got("v")}']
    elif how == 'nest':
        body = [change, f'match {at} {{', f'    {pat("w")} -> {{', '        mhits += 1',
                f'        mbeat({got("w")}, {after if after is not None else 0})', '    }',
                '    MBag.Empty -> mbeat(0, 0)', '}', read]
    else:
        body = [change, read]
    if subject == 'for':
        L.line('var mround = 0')
        L.open('for e in ' + {'global': 'gxs', 'method': 'self.xs', 'viewparam': 'mv',
                              'viewglobal': 'gxs.view()',
                              'sliceglobal': sliced}[where])
        L.open(f'if mround == {i}')
    L.open(f'match {at}')
    L.open(f'{pat("v")} ->')
    L.line('mhits += 1')
    for x in body:
        L.line(x)
    L.close()
    L.line('MBag.Empty -> mbeat(0, 0)')
    L.close()
    if subject == 'for':
        L.close()
        L.line('mround += 1')
        L.close()
    hits = 2 if how == 'nest' and after is not None else 1
    L.line(f'mbeat(mhits, {hits})')
    # the computed index ran once for each time the subject was evaluated
    L.line(f'mbeat(mcalls, {(2 if how == "nest" else 1) if subject == "computed" else 0})')
    L.line('return 0')
    given = 'mquiet' if near == 'other' else 'mchange'
    call = f'mscene({given})'
    if where == 'method':
        # the list is a field of a global object, and the loop is in a
        # method of it
        tops = []
        for t in g.tops:
            if t.startswith('var gxs: '):
                decl, lit = t[len('var gxs: '):].split(' = ', 1)
                t = (f'object MHold {{\n    var xs: {decl}\n    init() {{\n        self.xs = {lit}\n    }}\n'
                     '    func mscene(f: func() -> Void) -> Int {\n'
                     + '\n'.join('    ' + x for x in L.lines) + '\n    }\n}\nvar gh = MHold()')
            elif t.startswith('func mchange()'):
                t = t.replace('gxs', 'gh.xs')
            tops.append(t)
        g.tops[:] = tops
        call = f'gh.mscene({given})'
    elif where == 'viewparam':
        g.tops.append('func mscene(mv: View[MBag], f: func() -> Void) -> Int {\n'
                      + '\n'.join(L.lines) + '\n}')
        call = f'mscene(gxs.view(), {given})'
    else:
        g.tops.append('func mscene(f: func() -> Void) -> Int {\n' + '\n'.join(L.lines) + '\n}')
    b = Body()
    b.line(f'mbeat({call}, {i + 1 if how == "ret" else 0})')
    b.line('println("done")')
    # With the checker, the function value given to the function that
    # loops is E0377 for a list, an array of fixed size and a bounded
    # vector alike (#2261).
    g.safe = near is not None
    g.must = False
    return b


def area_matchslice(g):
    """area_matchmoved where every subject is the variable of a `for` loop
    over a slice of a view of the global, both made in the loop header
    (#2357). Over a list that is the loop over the list from the one bound
    to the other: the round holds the subject and the arm reads the
    numbers it matched, in a default build. Over an array of fixed size or
    a bounded vector it is a loop over a view, as before. With the checker
    the function value given to the function that loops is E0377."""
    return area_matchmoved(g, forced='sliceglobal')


def area_typeview(g):
    """An arm of a type match whose subject, a local binding, is replaced by
    code the arm cannot see into (#2019). The binding of such an arm is the
    variable itself, read as the type the arm names: a default build accepts
    the program, and the arm reads its binding through a view of its own,
    which goes to the parked value when the variable is replaced.

    `payload` is what the implementor the arm names owns: a list (`list`),
    nothing (`plain`: the interface has no drop, the store parks). `opt`
    makes the subject an optional of the interface. `route` is how the
    subject is reached and replaced:

      vartwin   a `var` parameter, replaced through another `var`
                parameter that is given the same variable
      boxed     a local a closure writes, replaced by that closure
      captured  the match is in a closure that captured the local, and
                another closure replaces it
      held      a `var` parameter given a field of an object, replaced by
                a function value that assigns the whole object (the
                field, for null) and names neither
      elem      a `var` parameter given an element of a global list,
                replaced by a function value that assigns that element:
                a list of interface values keeps its elements by
                implementor and lends one by its position, a list of
                optionals releases the old element out of a copy

    `op` is what the variable holds afterwards: another implementor
    (`other`), the same one with other numbers (`same`), null (`null`,
    optional only). `how` is the arm: it reads after the change
    (`direct`), after two changes (`twice`), after a method changed the
    variable in place and then after the replacement (`inplace`, list
    only), returns the number (`ret`), runs in a loop of three rounds
    (`loop`), leaves the loop by `break` (`brk`), matches the variable
    again after the change (`nest`).

    Every program checks what it reads against what the arm matched (a
    wrong number stops the run at an index out of range), and the test
    runs it under valgrind (PF_BORROW_MEMCHECK). Near misses (`g.safe`):
    the change is of another variable (`other`), comes after the match
    (`after`), or is the last thing the arm does (`last`)."""
    g.family = 'typeview'
    payload = g.pick('list', 'list', 'plain')
    opt = g.pick(False, False, True)
    route = g.pick('vartwin', 'boxed', 'captured', 'held', 'elem')
    op = g.pick('other', 'other', 'same', 'null')
    how = g.pick('direct', 'direct', 'twice', 'inplace', 'ret', 'loop', 'brk', 'nest')
    near = g.pick(None, None, None, None, 'other', 'after', 'last')
    if op == 'null' and not opt:
        op = 'other'
    if how == 'inplace' and payload != 'list':
        how = 'direct'
    if near == 'other' and route == 'captured':
        near = None
    if near is not None and how != 'direct':
        how = 'direct'
    if route == 'captured' and how in ('ret', 'brk'):
        how = 'direct'
    if route in ('held', 'elem') and how == 'inplace':
        how = 'direct'
    if opt and how == 'inplace' and route != 'vartwin':
        # The in-place change is made by a closure, which needs the optional
        # narrowed there, and a null check does not narrow a `var` that a
        # closure captures (#1672).
        how = 'direct'

    g.tops.append('interface TShape {\n    readonly func first() -> Int\n    func bump()\n}')
    if payload == 'list':
        g.tops.append('object TRound impl TShape {\n    var n: Int\n    var parts: [Int]\n'
                      '    init(n: Int, parts: [Int]) {\n        self.n = n\n        self.parts = parts.copy()\n    }\n'
                      '    readonly func first() -> Int { return self.parts[0] }\n'
                      '    func bump() {\n        self.n = self.n + 1\n        var i = 0\n'
                      '        while i < 40 {\n            self.parts.push(self.n)\n            i += 1\n        }\n    }\n}')
        full = lambda k: f'TRound(1, [{k}, 2, 3])'
        got = lambda v: f'{v}.parts[0]'
    else:
        g.tops.append('object TRound impl TShape {\n    var n: Int\n    var k: Int\n'
                      '    init(n: Int, k: Int) {\n        self.n = n\n        self.k = k\n    }\n'
                      '    readonly func first() -> Int { return self.k }\n'
                      '    func bump() { self.n = self.n + 1 }\n}')
        full = lambda k: f'TRound(1, {k})'
        got = lambda v: f'{v}.k'
    g.tops.append('object TFlat impl TShape {\n    var a: Int\n    var b: Int\n    var c: Int\n'
                  '    init(a: Int) {\n        self.a = a\n        self.b = 4096\n        self.c = 4096\n    }\n'
                  '    readonly func first() -> Int { return self.a }\n'
                  '    func bump() { self.a = self.a + 1 }\n}')
    g.tops.append('var tnone: [Int] = []')
    g.tops.append('func tbeat(n: Int, want: Int) {\n    if n != want {\n        println("{tnone[5]}")\n    }\n}')
    g.tops.append('func trun(f: func() -> Void) {\n    f()\n}')
    ty = 'TShape?' if opt else 'TShape'
    fresh = {'other': 'TFlat(4096)', 'same': full(50), 'null': 'null'}[op]
    later = 50 if op == 'same' else None        # what a new arm of TRound reads
    tail = ['else -> tbeat(0, 0)'] if opt else []
    b = Body()
    params, change, call, pre = '', None, None, []
    if route == 'vartwin':
        params, change = f'var ts: {ty}, var tq: {ty}', f'tq = {fresh}'
        b.line(f'var ta: {ty} = {full(1)}')
        b.line(f'var tb: {ty} = {full(1)}')
        call = 'tscene(ta, tb)' if near == 'other' else 'tscene(ta, ta)'
    elif route == 'held':
        g.tops.append(f'object TBox {{\n    var s: {ty}\n    init(s: TShape) {{\n        self.s = s.copy()\n    }}\n}}')
        params, change = f'var ts: {ty}, tf: func() -> Void', 'trun(tf)'
        b.line(f'var tbox = TBox({full(1)})')
        b.line(f'var tzed = TBox({full(1)})')
        tgt = 'tzed' if near == 'other' else 'tbox'
        b.line(f'val tf = func() {{\n    ' +
               (f'{tgt}.s = null' if op == 'null' else f'{tgt} = TBox({fresh})') + '\n}')
        call = 'tscene(tbox.s, tf)'
    elif route == 'elem':
        params, change = f'var ts: {ty}, tf: func() -> Void', 'trun(tf)'
        g.tops.append(f'var tlist: [{ty}] = [{full(1)}, TFlat(4096), {full(1)}]')
        g.tops.append(f'func tswap() {{\n    tlist[{2 if near == "other" else 0}] = {fresh}\n}}')
        call = 'tscene(tlist[0], tswap)'
    else:
        params, change = '', 'trun(tf)'
        pre = [f'var ts: {ty} = {full(1)}', f'var tz: {ty} = {full(1)}',
               f'val tf = func() {{\n    {"tz" if near == "other" else "ts"} = {fresh}\n}}']
        call = 'tscene()'
        if how == 'inplace':
            pre.append('val tb2 = func() {\n    ' +
                       ('if ts != null {\n        ts.bump()\n    }' if opt else 'ts.bump()') + '\n}')
    changed = near != 'other'

    g.tag(payload, 'opt' if opt else 'plainsubj', route, op, how, near or 'breaks')
    L = Body(1)
    for x in pre:
        L.line(x)
    L.line('var twant = 1')
    L.line('var thits = 0')
    hits = 1
    if route == 'captured':
        L.open('val tg = func()')
    def arm(body_lines):
        L.open('match ts')
        L.open('TRound(v) ->')
        L.line('thits += 1')
        for x in body_lines:
            L.line(x)
        L.close()
        L.line('TFlat(w) -> tbeat(w.b, 4096)')
        for x in tail:
            L.line(x)
        L.close()
    read = f'tbeat({got("v")}, twant)'
    if near == 'after':
        arm([read])
        L.line(change)
    elif near == 'last':
        arm([read, change])
    elif how == 'direct':
        arm([change, read, 'tbeat(v.n, 1)'])
    elif how == 'twice':
        arm([change, read, change, read])
    elif how == 'inplace':
        bump = 'if ts != null {\n    ts.bump()\n}' if opt else 'ts.bump()'
        bump = bump.replace('ts', 'tq') if route == 'vartwin' else 'trun(tb2)'
        # the in-place change is of the variable the arm reads, whichever
        # variable the replacement is of
        arm([bump, 'tbeat(v.n, 2)', 'tbeat(v.parts.len(), 43)', change, read, 'tbeat(v.n, 2)'])
    elif how == 'ret':
        arm([change, f'return {got("v")}'])
    elif how in ('loop', 'brk'):
        L.line('var ti = 0')
        L.open('while ti < 3')
        body = [change, read]
        if changed and later is not None:
            body.append(f'twant = {later}')
        if how == 'brk':
            body += ['if ti == 1 {', '    break', '}']
        arm(body)
        L.line('ti += 1')
        L.close()
        rounds = 2 if how == 'brk' else 3
        hits = rounds if (not changed or later is not None) else 1
    else:
        L.open('match ts')
        L.open('TRound(v) ->')
        L.line('thits += 1')
        L.line(change)
        L.open('match ts')
        L.open('TRound(u) ->')
        L.line('thits += 1')
        L.line(f'tbeat({got("u")}, {later if changed and later is not None else 1})')
        L.close()
        L.line('TFlat(w) -> tbeat(w.b, 4096)')
        for x in tail:
            L.line(x)
        L.close()
        L.line(read)
        L.close()
        L.line('TFlat(w) -> tbeat(w.b, 4096)')
        for x in tail:
            L.line(x)
        L.close()
        hits = 2 if (not changed or later is not None) else 1
    if route == 'captured':
        L.close()
        L.line('tg()')
    L.line(f'tbeat(thits, {hits})')
    L.line('return 0')
    body = '\n'.join(L.lines)
    g.tops.append(f'func tscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'tbeat({call}, {1 if how == "ret" else 0})')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    return b


def area_typefor(g, early=False):
    """An arm of a type match on the variable of a `for` loop, where code
    the arm runs replaces the element the variable is a copy of (#2192).
    The variable is the bytes of the element, copied without a retain: a
    default build accepts the program, and the arm reads its binding
    through a view held at the element, which goes to the parked value
    when the element is assigned.

    `payload` is what the implementor the arm names owns: a list (`list`)
    or nothing (`plain`). `opt` makes the elements optionals of the
    interface. `cont` is what the loop is over: a list (`list`), an array
    of fixed size (`fixed`), a bounded vector (`bounded`). `route` is where
    it is and who assigns the element:

      global    a global, assigned by a function
      varparam  a local of the function, given to a `var` parameter of
                the function that assigns
      field     a field of an object behind a handle, assigned by a
                function value that holds another handle
      selfmeth  a field of the receiver, assigned by a method
      nested    the variable of an outer loop over a global list of
                lists (`list` only)

    `op` is what the element holds afterwards: another implementor
    (`other`), the same one with other numbers (`same`), null (`null`,
    optional only). `how` is the arm: it reads after the change
    (`direct`), after two changes (`twice`), returns the number (`ret`),
    leaves the round by `continue` once (`cont`) or the loop by `break`
    (`brk`).

    Only the element of the round is ever assigned, and the variable
    itself is not read after the change: a later round of a loop over an
    array of fixed size, and the variable after the change, are #2136.
    Every program checks what it reads against what the arm matched, and
    the test runs it under valgrind (PF_BORROW_MEMCHECK). Near misses
    (`g.safe`): the change is of a twin of the list (`other`), comes after
    the match (`after`), or is the last thing the arm does (`last`).

    With `early` (area_typeearly, #2493) the loop is over a list of
    interface values, whose round keeps the variable (#2218), and the
    round makes the change once more before the match starts: the element
    is already another value when the arm is entered, and the arm, which
    changes it again, still reads the value the round started with. `big`
    then makes the implementor the arm names one that is kept in the
    column of its type."""
    g.family = 'typefor'
    payload = g.pick('list', 'list', 'plain')
    opt = g.pick(False, False, True)
    cont = g.pick('list', 'list', 'fixed', 'bounded')
    route = g.pick('global', 'global', 'varparam', 'field', 'selfmeth', 'nested')
    op = g.pick('other', 'other', 'same', 'null')
    how = g.pick('direct', 'direct', 'twice', 'ret', 'cont', 'brk')
    near = g.pick(None, None, None, None, 'other', 'after', 'last')
    if op == 'null' and not opt:
        op = 'other'
    if route == 'nested':
        cont = 'list'
    if near is not None and how != 'direct':
        how = 'direct'
    if near == 'other' and route == 'selfmeth':
        near = None
    big = False
    if early:
        big = g.pick(False, True)
        cont, opt = 'list', False
        if op == 'null':
            op = 'other'
        if near in ('after', 'last'):
            near = None

    # the fields that make FRound too large to lie in the interface value
    pad = ''.join(f'    val p{k}: Int\n' for k in range(8)) if big else ''
    padv = ', 0' * 8 if big else ''
    g.tops.append('interface FShape {\n    readonly func first() -> Int\n}')
    if payload == 'list':
        g.tops.append(f'object FRound impl FShape {{\n    val n: Int\n    val parts: [Int]\n{pad}'
                      '    readonly func first() -> Int { return self.parts[0] }\n}')
        full = lambda k: f'FRound(1, [{k}, 2, 3]{padv})'
        got = lambda v: f'{v}.parts[0]'
    else:
        g.tops.append(f'object FRound impl FShape {{\n    val n: Int\n    val k: Int\n{pad}'
                      '    readonly func first() -> Int { return self.k }\n}')
        full = lambda k: f'FRound(1, {k}{padv})'
        got = lambda v: f'{v}.k'
    g.tops.append('object FFlat impl FShape {\n    val a: Int\n    val b: Int\n    val c: Int\n'
                  '    readonly func first() -> Int { return self.a }\n}')
    g.tops.append('var fnone: [Int] = []')
    g.tops.append('func fbeat(n: Int, want: Int) {\n    if n != want {\n        println("{fnone[5]}")\n    }\n}')
    g.tops.append('func frun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('var fcur: Int = 0')
    ty = 'FShape?' if opt else 'FShape'
    C = {'list': f'[{ty}]', 'fixed': f'[{ty}; 3]', 'bounded': f'[{ty}; <=4]'}[cont]
    lit = f'[{full(11)}, FFlat(4096, 4096, 4096), {full(13)}]'
    fresh = {'other': 'FFlat(7, 4096, 4096)', 'same': full(50), 'null': 'null'}[op]
    tail = ['else -> fbeat(0, 0)'] if opt else []
    b = Body()
    L = Body(2 if route == 'selfmeth' else 1)
    params, call, over, change = '', 'fscene()', None, None
    if route == 'global':
        g.tops.append(f'var fxs: {C} = {lit}')
        g.tops.append(f'var fos: {C} = {lit}')
        g.tops.append(f'func fswap() {{\n    {"fos" if near == "other" else "fxs"}[fcur] = {fresh}\n}}')
        over, change = 'fxs', 'fswap()'
    elif route == 'varparam':
        g.tops.append(f'func fset(var l: {C}) {{\n    l[fcur] = {fresh}\n}}')
        L.line(f'var fl: {C} = {lit}')
        L.line(f'var fo: {C} = {lit}')
        over, change = 'fl', f'fset({"fo" if near == "other" else "fl"})'
    elif route == 'field':
        g.tops.append(f'object FBox {{\n    var items: {C}\n    var twin: {C}\n    init() {{\n'
                      f'        self.items = {lit}\n        self.twin = {lit}\n    }}\n}}')
        params, call = 'a: shared FBox, f: func() -> Void', 'fscene(fh, ff)'
        b.line('val fh = shared FBox()')
        b.line('val fk = fh')
        b.line(f'val ff = func() {{\n    fk.{"twin" if near == "other" else "items"}[fcur] = {fresh}\n}}')
        over, change = 'a.items', 'frun(f)'
    elif route == 'selfmeth':
        call = 'fb.fscene()'
        b.line('var fb = FBag()')
        over, change = 'self.items', 'self.fswap()'
    else:
        g.tops.append(f'var fgs: [[{ty}]] = [[{full(11)}], [FFlat(4096, 4096, 4096)], [{full(13)}]]')
        g.tops.append(f'var fgo: [[{ty}]] = [[{full(11)}], [FFlat(4096, 4096, 4096)], [{full(13)}]]')
        g.tops.append(f'func fswap() {{\n    {"fgo" if near == "other" else "fgs"}[fcur][0] = {fresh}\n}}')
        over, change = 'frow', 'fswap()'
    g.tag(payload, 'opt' if opt else 'plainelem', cont, route, op, how, near or 'breaks')
    if early:
        g.tag('early', 'big' if big else 'inline')

    L.line('var fhits = 0')
    L.line('var fi = 0')
    L.line('var fskip = true')
    if route == 'nested':
        L.open('for frow in fgs')
    L.open(f'for fx in {over}')
    if route != 'nested':
        L.line('fcur = fi')
        L.line('fi += 1')
    if early:
        L.line(change)
    L.open('match fx')
    L.open('FRound(v) ->')
    L.line('fhits += 1')
    read = f'fbeat({got("v")}, 11 + fcur)'
    hits = 2
    if near == 'after':
        L.line(read)
    elif near == 'last':
        L.line(read)
        L.line(change)
    elif how == 'direct':
        L.line(change)
        L.line(read)
        L.line('fbeat(v.n, 1)')
    elif how == 'twice':
        L.line(change)
        L.line(read)
        L.line(change)
        L.line(read)
    elif how == 'ret':
        L.line(change)
        L.line(f'return {got("v")}')
        hits = 1
    elif how == 'cont':
        L.line(change)
        L.open('if fskip')
        L.line('fskip = false')
        L.line('continue')
        L.close()
        L.line(read)
    else:
        L.line(change)
        L.line(read)
        L.line('break')
        hits = 2 if route == 'nested' else 1    # the inner loop is the one left
    L.close()
    L.line('FFlat(w) -> fbeat(w.b, 4096)')
    for x in tail:
        L.line(x)
    L.close()
    if near == 'after':
        L.line(change)
    L.close()
    if route == 'nested':
        L.line('fcur += 1')
        L.close()
    if how != 'ret':
        L.line(f'fbeat(fhits, {hits})')
    L.line('return 0')
    body = '\n'.join(L.lines)
    if route == 'selfmeth':
        g.tops.append(f'object FBag {{\n    var items: {C}\n    init() {{\n        self.items = {lit}\n    }}\n'
                      f'    func fswap() {{\n        self.items[fcur] = {fresh}\n    }}\n'
                      f'    func fscene() -> Int {{\n{body}\n    }}\n}}')
    else:
        g.tops.append(f'func fscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'fbeat({call}, {11 if how == "ret" else 0})')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    return b


def area_typeearly(g):
    """area_typefor for a round that replaces its own element before the
    type match on the variable starts (#2493). Seeds of its own."""
    return area_typefor(g, early=True)


def area_ifaceheld(g):
    """An interface value lent by value to an operation while code the
    operation runs replaces the place it was read from (#2023): a default
    build accepts the program, and the generated code holds the place for
    the operation, so the release of the replaced value waits for its end.

    `kind` is what is lent: an interface value (`plain`), an optional one
    (`opt`; an optional local narrowed by a null check was a third kind
    until #1672, which does not narrow a `var` a closure shares). `site`
    is the operation: an argument of a function that runs a function value
    and reads its parameter (`arg`), the same reading through a type match
    (`match`), the receiver of a method that is given the value (`recv`),
    an argument before a later argument that runs the change (`later`), an
    argument beside a `var` parameter given the same variable (`twin`).
    `route` is where the place is: a local a closure shares (`boxed`), a
    global, a field behind a handle (`field`), a field of the receiver
    (`selfmeth`), an element of a fixed array (`fixed`), a field of an
    element of a list (`elem`; the list is pinned for the operation). `op` is what the
    place holds afterwards: a value of another type that owns nothing
    (`dot`), another value of the same type (`refill`), `null`. `how`:
    once (`direct`) or in a loop of three rounds, each reading what the
    round before left (`loop`).

    Every program checks what the callee read against what the place held
    when it was lent, and the test runs it under valgrind
    (PF_BORROW_MEMCHECK): a read of freed memory, a leak of the parked
    value and a wrong value all fail. Near miss (`g.safe`): the change is
    of another place of the same type (`other`)."""
    g.family = 'ifaceheld'
    kind = g.pick('plain', 'plain', 'plain', 'opt', 'narrow')
    site = g.pick('arg', 'arg', 'match', 'recv', 'later', 'twin')
    route = g.pick('boxed', 'boxed', 'global', 'field', 'selfmeth', 'fixed', 'elem')
    op = g.pick('dot', 'refill', 'null')
    how = g.pick('direct', 'direct', 'loop')
    near = g.pick(None, None, None, 'other')
    if site == 'twin':
        route, kind = 'boxed', 'plain'
    if kind == 'narrow':
        # A null check does not narrow a `var` that a closure captures
        # (#1672), so the narrowed local cannot be lent while a closure
        # replaces it: the draw is kept and writes the optional one.
        kind = 'opt'
    if kind != 'plain' and site not in ('arg', 'match'):
        site = 'arg'
    if op == 'null' and kind == 'plain':
        op = 'dot'
    if near == 'other' and route == 'selfmeth':
        near = None

    opt = kind != 'plain'
    T = 'IShow?' if opt else 'IShow'
    full = lambda k: f'ILab(1, [{k}, 2, 3])'
    fresh = {'dot': 'IDot(50)', 'refill': full(50), 'null': 'null'}[op]
    later = -1 if op == 'null' else 50      # what a read of the place gives after the change
    g.tops.append('interface IShow {\n    readonly func first() -> Int\n'
                  '    readonly func first_after(f: func() -> Void) -> Int\n}')
    g.tops.append('object ILab impl IShow {\n    val n: Int\n    val parts: [Int]\n'
                  '    readonly func first() -> Int { return self.parts[0] }\n'
                  '    readonly func first_after(f: func() -> Void) -> Int {\n        f()\n'
                  '        return self.parts[0]\n    }\n}')
    g.tops.append('object IDot impl IShow {\n    val n: Int\n'
                  '    readonly func first() -> Int { return self.n }\n'
                  '    readonly func first_after(f: func() -> Void) -> Int {\n        f()\n'
                  '        return self.n\n    }\n}')
    g.tops.append('var inone: [Int] = []')
    g.tops.append('func ibeat(n: Int, want: Int) {\n    if n != want {\n        println("{inone[5]}")\n    }\n}')
    g.tops.append('func irun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('func icall(f: func() -> Void) -> Int {\n    f()\n    return 0\n}')
    if site == 'match':
        g.tops.append('func iread(a: IShow, f: func() -> Void) -> Int {\n    match a {\n'
                      '        ILab(l) -> {\n            irun(f)\n            return l.parts[0]\n        }\n'
                      '        IDot(d) -> {\n            irun(f)\n            return d.n\n        }\n    }\n'
                      '    return 0\n}')
    else:
        g.tops.append('func iread(a: IShow, f: func() -> Void) -> Int {\n    irun(f)\n    return a.first()\n}')
    g.tops.append('func iread_opt(a: IShow?, f: func() -> Void) -> Int {\n    if a != null {\n'
                  '        return iread(a, f)\n    }\n    irun(f)\n    return -1\n}')
    g.tops.append('func ipair(a: IShow, n: Int) -> Int {\n    return a.first() + n\n}')
    twin_fresh = 'IDot(50)' if op == 'null' else fresh
    g.tops.append(f'func itwin(a: IShow, var b: IShow) -> Int {{\n    b = {twin_fresh}\n    return a.first()\n}}')
    hold = ('object IHold {\n    var s: ' + T + '\n    var o: ' + T + '\n    init() {\n'
            f'        self.s = {full(1)}\n        self.o = {full(2)}\n    }}\n')

    b = Body()
    L = Body(2 if route == 'selfmeth' else 1)
    params, call = '', 'iscene()'
    if route == 'boxed':
        L.line(f'var ms: {T} = {full(1)}')
        L.line(f'var mo: {T} = {full(2)}')
        place, target = 'ms', 'mo' if near == 'other' else 'ms'
    elif route == 'global':
        g.tops.append(f'var gis: {T} = {full(1)}')
        g.tops.append(f'var gio: {T} = {full(2)}')
        place, target = 'gis', 'gio' if near == 'other' else 'gis'
    elif route == 'field':
        g.tops.append(hold + '}')
        params, call = 'a: shared IHold', 'iscene(ih)'
        b.line('val ih = shared IHold()')
        place, target = 'a.s', 'a.o' if near == 'other' else 'a.s'
    elif route == 'selfmeth':
        params, call = 'f: func() -> Void', f'ih.iscene(func() {{\n    ih.s = {fresh}\n}})'
        b.line('val ih = shared IHold()')
        place, target = 'self.s', None
    elif route == 'elem':
        g.tops.append(hold + '}')
        g.tops.append('var gxs: [IHold] = []')
        b.line('gxs.push(IHold())')
        b.line('gxs.push(IHold())')
        place, target = 'gxs[1].s', 'gxs[1].o' if near == 'other' else 'gxs[1].s'
    else:
        g.tops.append(f'var gfx: [{T}; 2] = [{full(1)}, {full(2)}]')
        place, target = 'gfx[0]', 'gfx[1]' if near == 'other' else 'gfx[0]'
    if route == 'elem':
        # a closure may not capture the list: a function of the program
        g.tops.append(f'func ielem() {{\n    {target} = {fresh}\n}}')
        fv = 'ielem'
    elif target:
        L.line(f'val mf = func() {{\n    {target} = {fresh}\n}}')
        fv = 'mf'
    else:
        fv = 'f'
    changed = near != 'other'
    g.tag(kind, site, route, op, how, near or 'breaks')

    if site == 'twin':
        use = f'itwin(ms, {"mo" if near == "other" else "ms"})'
    elif site == 'recv':
        use = f'{place}.first_after({fv})'
    elif site == 'later':
        use = f'ipair({place}, icall({fv}))'
    elif kind == 'opt':
        use = f'iread_opt({place}, {fv})'
    else:
        use = f'iread({place}, {fv})'
    L.line('var mwant = 1')
    def once():
        if kind == 'narrow':
            L.open(f'if {place} != null')
            L.line(f'ibeat({use}, mwant)')
            L.close(' else {')
            L.depth += 1
            L.line('ibeat(-1, mwant)')
            L.close()
        else:
            L.line(f'ibeat({use}, mwant)')
    if how == 'loop':
        L.line('var mi = 0')
        L.open('while mi < 3')
        once()
        if changed:
            L.line(f'mwant = {later}')
        L.line('mi += 1')
        L.close()
    else:
        once()
    L.line('return 0')
    body = '\n'.join(L.lines)
    if route == 'selfmeth':
        g.tops.append(hold + f'    func iscene({params}) -> Int {{\n{body}\n    }}\n}}')
    else:
        g.tops.append(f'func iscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'ibeat({call}, 0)')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    return b


def area_typeptr(g):
    """A checked pointer made from the binding of an arm of a type match
    whose subject, a local binding, other code can replace (#2024). The
    binding is the variable itself until the variable is replaced, and the
    value the arm matched from then on (area_typeview), so a pointer made
    from it refers to one or to the other, by when it was made:

      before the replacement  it refers to the variable. It is good until
                the variable takes another value or the arm ends, whichever
                is first; a read after that stops ("stale pointer
                dereference"). Before #2024 it carried the generation of the
                variable, which outlives both: the read gave the new value
                as the old type.
      after the replacement   it refers to the parked value, which lives
                until the arm ends; a read after the arm stops ("dangling
                stack pointer").

    `payload`, `opt`, `route` and `op` are those of area_typeview. `made` is
    when the pointer is made (`before`, `after` the change). `use` is the
    read: through a pointer of the arm (`local`), by a function the pointer
    is handed to (`call`), by a function that is handed the pointer and the
    function value that makes the change, and reads after running it
    (`lent`: made before, by construction), after the arm through a pointer
    the function kept (`kept`), twice in a loop that changes the variable
    between the two (`loop`: made before). `near` is None, or the change is
    of another variable (`other`), or there is none (`none`). `known`: the
    change is made by a function the compiler knows and calls by its name
    (the second `var` parameter handed on, the function that assigns the
    element), with no other statement between two reads through the
    pointer: the second check is one the compiler may drop only when the
    callee cannot release anything.
    With `boxed` and `other` no closure writes the subject: it is a private
    local, which takes no view, and a pointer to it outlives the arm.

    The model: the read stops iff it is after the arm, or the pointer was
    made before a change of the subject that comes before the read. Every
    read that is to pass is checked against the number the arm matched,
    before the change too, and the test runs under valgrind: a read of
    freed memory fails whatever the exit. A program that is to stop and
    runs to its end is `missed`; one that is to pass and stops fails too
    (`disagree` or `missed`)."""
    g.family = 'typeptr'
    payload = g.pick('list', 'list', 'plain')
    opt = g.pick(False, False, True)
    route = g.pick('vartwin', 'boxed', 'captured', 'held', 'elem')
    op = g.pick('other', 'other', 'same', 'null')
    made = g.pick('before', 'before', 'after')
    use = g.pick('local', 'call', 'lent', 'kept', 'loop')
    near = g.pick(None, None, None, 'other', 'none')
    known = g.pick(False, False, True)
    if op == 'null' and not opt:
        op = 'other'
    if near == 'other' and route == 'captured':
        near = 'none'
    if route not in ('vartwin', 'elem'):
        known = False
    if use == 'lent' and (route == 'vartwin' or known):
        use = 'call'            # the change is a statement of the arm there
    if use in ('lent', 'loop'):
        made = 'before'

    g.tops.append('interface TShape {\n    readonly func first() -> Int\n}')
    if payload == 'list':
        g.tops.append('object TRound impl TShape {\n    var n: Int\n    var parts: [Int]\n'
                      '    init(n: Int, parts: [Int]) {\n        self.n = n\n        self.parts = parts.copy()\n    }\n'
                      '    readonly func first() -> Int { return self.parts[0] }\n}')
        full = lambda k: f'TRound(1, [{k}, 2, 3])'
        got = lambda v: f'{v}.parts[0]'
    else:
        g.tops.append('object TRound impl TShape {\n    var n: Int\n    var k: Int\n'
                      '    init(n: Int, k: Int) {\n        self.n = n\n        self.k = k\n    }\n'
                      '    readonly func first() -> Int { return self.k }\n}')
        full = lambda k: f'TRound(1, {k})'
        got = lambda v: f'{v}.k'
    g.tops.append('object TFlat impl TShape {\n    var a: Int\n    var b: Int\n    var c: Int\n'
                  '    init(a: Int) {\n        self.a = a\n        self.b = 4096\n        self.c = 4096\n    }\n'
                  '    readonly func first() -> Int { return self.a }\n}')
    g.tops.append('var tnone: [Int] = []')
    g.tops.append('func tbeat(n: Int, want: Int) {\n    if n != want {\n        println("{tnone[5]}")\n    }\n}')
    g.tops.append('func trun(f: func() -> Void) {\n    f()\n}')
    g.tops.append(f'func tpeek(p: *TRound) -> Int {{\n    return {got("p")}\n}}')
    g.tops.append('func tlend(p: *TRound, f: func() -> Void) -> Int {\n'
                  f'    tbeat({got("p")}, 1)\n    f()\n    return {got("p")}\n}}')
    ty = 'TShape?' if opt else 'TShape'
    fresh = {'other': 'TFlat(4096)', 'same': full(50), 'null': 'null'}[op]
    tail = ['else -> tbeat(0, 0)'] if opt else []
    b = Body()
    params, change, call, pre = '', None, None, []
    if route == 'vartwin':
        params, change = f'var ts: {ty}, var tq: {ty}', f'tq = {fresh}'
        if known:
            g.tops.append(f'func tset(var s: {ty}) {{\n    s = {fresh}\n}}')
            change = 'tset(tq)'
        b.line(f'var ta: {ty} = {full(1)}')
        b.line(f'var tb: {ty} = {full(1)}')
        call = 'tscene(ta, tb)' if near == 'other' else 'tscene(ta, ta)'
    elif route == 'held':
        g.tops.append(f'object TBox {{\n    var s: {ty}\n    init(s: TShape) {{\n        self.s = s.copy()\n    }}\n}}')
        params, change = f'var ts: {ty}, tf: func() -> Void', 'trun(tf)'
        b.line(f'var tbox = TBox({full(1)})')
        b.line(f'var tzed = TBox({full(1)})')
        tgt = 'tzed' if near == 'other' else 'tbox'
        b.line(f'val tf = func() {{\n    ' +
               (f'{tgt}.s = null' if op == 'null' else f'{tgt} = TBox({fresh})') + '\n}')
        call = 'tscene(tbox.s, tf)'
    elif route == 'elem':
        params, change = f'var ts: {ty}, tf: func() -> Void', 'trun(tf)'
        g.tops.append(f'var tlist: [{ty}] = [{full(1)}, TFlat(4096), {full(1)}]')
        g.tops.append(f'func tswap() {{\n    tlist[{2 if near == "other" else 0}] = {fresh}\n}}')
        call = 'tscene(tlist[0], tswap)'
        if known:
            change = 'tswap()'
    else:
        params, change = '', 'trun(tf)'
        pre = [f'var ts: {ty} = {full(1)}', f'var tz: {ty} = {full(1)}',
               f'val tf = func() {{\n    {"tz" if near == "other" else "ts"} = {fresh}\n}}']
        call = 'tscene()'
    fval = 'tf' if change == 'trun(tf)' else None
    changed = near is None
    if near == 'none':
        change = 'tbeat(1, 1)'
        if fval:
            pre.append('val tidle = func() {\n    tbeat(1, 1)\n}')
            fval = 'tidle'

    g.tag(payload, 'opt' if opt else 'plainsubj', route, op, made, use, near or 'breaks',
          'known' if known else 'unseen')
    L = Body(1)
    for x in pre:
        L.line(x)
    if route == 'captured':
        L.open('val tg = func()')
    if use == 'kept':
        L.line('var tkeep: ?*TRound = null')
    arm = []
    stops = False
    if use == 'kept':
        # read after the arm: the pointer ended with the arm either way
        arm = [change, 'tkeep = v'] if made == 'after' else ['tkeep = v', f'tbeat({got("v")}, 1)', change]
        # (a local no closure writes is private: its arm reads it in place
        # without a view, the pointer is to the local and outlives the arm)
        stops = not (route == 'boxed' and near == 'other')
    elif use == 'lent':
        arm = [f'tbeat(tlend(v, {fval}), 1)']
        stops = changed
    elif use == 'loop':
        arm = ['val tp: *TRound = v', 'var ti = 0', 'while ti < 2 {',
               f'    tbeat({got("tp")}, 1)', f'    {change}', '    ti += 1', '}']
        stops = changed
    else:
        read = f'tbeat({got("tp")}, 1)' if use == 'local' else 'tbeat(tpeek(tp), 1)'
        if made == 'before':
            arm = ['val tp: *TRound = v', read, change, read]
            if known and use == 'local':
                # two reads of one pointer value with the call alone between
                arm = ['val tp: *TRound = v', f'val t1 = {got("tp")}', change,
                       f'tbeat(t1 + {got("tp")}, 2)']
            stops = changed
        else:
            arm = [change, 'val tp: *TRound = v', read, f'tbeat({got("v")}, 1)']
    L.open('match ts')
    L.open('TRound(v) ->')
    for x in arm:
        L.line(x)
    L.close()
    L.line('TFlat(w) -> tbeat(w.b, 4096)')
    for x in tail:
        L.line(x)
    L.close()
    if use == 'kept':
        L.open('if tkeep != null')
        L.line(f'tbeat({got("tkeep")}, 1)')
        L.close()
    if route == 'captured':
        L.close()
        L.line('tg()')
    L.line('return 0')
    body = '\n'.join(L.lines)
    g.tops.append(f'func tscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'tbeat({call}, 0)')
    b.line('println("done")')
    g.safe = not stops
    g.must = False
    return b


def area_carried(g):
    """A value lent by value to a function of the program while a function
    value the callee runs replaces the place it was read from, and that
    function value is no operand of a function type (#2050): a default
    build accepts the program, and the generated code keeps the operand
    because of what the callee does, not because of the operand types.

    `kind` is what is lent, each a kind the callee does not hold itself:
    an interface value (`iface`), an optional one (`optiface`), a recursive
    enum (`tree`), an object that holds one (`grove`), a fixed array of
    strings (`fixed`). `carrier` is how the function value reaches the
    callee: in an object given beside the operand (`object`), in an object
    inside that one (`deep`), in a list (`list`), in an object behind a
    handle (`handle`), in a global the callee calls (`global`), in the
    receiver of the method (`self`), in an interface value whose method
    runs it (`runner`), in an object the callee hands to another function
    (`nested`); or there is none and the callee assigns the place by name
    (`assigns`, with a global place). `route` is where the place is: a
    local a closure shares (`boxed`), a global, a field behind a handle
    (`field`). `op` is what the place holds afterwards: another value of
    the same kind (`refill`), for an interface a value of a type that owns
    nothing (`dot`), `null` for the optional. `how`: once (`direct`) or in
    a loop of three rounds, each reading what the round before left
    (`loop`).

    Every program checks what the callee read against what the place held
    when it was lent, and the test runs it under valgrind
    (PF_BORROW_MEMCHECK): a read of freed memory, a leak and a wrong value
    all fail. Near miss (`g.safe`): the change is of another place of the
    same type (`other`)."""
    g.family = 'carried'
    kind = g.pick('iface', 'optiface', 'tree', 'tree', 'grove', 'fixed')
    carrier = g.pick('object', 'object', 'deep', 'list', 'handle', 'global', 'self', 'runner',
                     'nested', 'assigns')
    route = g.pick('boxed', 'boxed', 'global', 'field')
    op = g.pick('refill', 'refill', 'dot', 'null')
    how = g.pick('direct', 'direct', 'loop')
    near = g.pick(None, None, None, 'other')
    if carrier == 'assigns':
        route = 'global'
    if op == 'dot' and kind not in ('iface', 'optiface'):
        op = 'refill'
    if op == 'null' and kind != 'optiface':
        op = 'refill'

    T = {'iface': 'KShow', 'optiface': 'KShow?', 'tree': 'KTree', 'grove': 'KGrove',
         'fixed': '[String; 2]'}[kind]
    def full(k):
        if kind in ('iface', 'optiface'):
            return f'KLab(1, [{k}, 2, 3])'
        if kind == 'tree':
            return f'KTree.Fork(KTree.Leaf("ab".repeat({20 + k})), KTree.Leaf("c"))'
        if kind == 'grove':
            return f'KGrove(KTree.Fork(KTree.Leaf("ab".repeat({20 + k})), KTree.Leaf("c")), {k})'
        return f'["ab".repeat({20 + k}), "c"]'
    def want(k):
        if kind in ('iface', 'optiface'):
            return k
        if kind == 'tree':
            return 2 * (20 + k) + 1
        if kind == 'grove':
            return 2 * (20 + k) + 1 + k
        return 2 * (20 + k) + 1
    fresh = {'refill': full(50), 'dot': 'KDot(50)', 'null': 'null'}[op]
    later = -1 if op == 'null' else 50 if op == 'dot' else want(50)
    read = {'iface': 'a.first()', 'optiface': 'kopt(a)', 'tree': 'ktree(a)',
            'grove': 'ktree(a.t) + a.n', 'fixed': 'a[0].len() + a[1].len()'}[kind]

    g.tops.append('interface KShow {\n    readonly func first() -> Int\n}')
    g.tops.append('object KLab impl KShow {\n    val n: Int\n    val parts: [Int]\n'
                  '    readonly func first() -> Int { return self.parts[0] }\n}')
    g.tops.append('object KDot impl KShow {\n    val n: Int\n'
                  '    readonly func first() -> Int { return self.n }\n}')
    g.tops.append('enum KTree {\n    Leaf(String),\n    Fork(KTree, KTree)\n}')
    g.tops.append('object KGrove {\n    val t: KTree\n    val n: Int\n}')
    g.tops.append('func ktree(t: KTree) -> Int {\n    match t {\n'
                  '        KTree.Leaf(s) -> { return s.len() }\n'
                  '        KTree.Fork(l, r) -> { return ktree(l) + ktree(r) }\n    }\n}')
    g.tops.append('func kopt(a: KShow?) -> Int {\n    if a != null {\n        return a.first()\n    }\n'
                  '    return -1\n}')
    g.tops.append('var knone: [Int] = []')
    g.tops.append('func kbeat(n: Int, want: Int) {\n    if n != want {\n        println("{knone[5]}")\n    }\n}')
    g.tops.append('object KBx {\n    val f: func() -> Void\n}')
    g.tops.append('object KDeep {\n    val inner: KBx\n}')
    g.tops.append('interface KRun {\n    readonly func run()\n}')
    g.tops.append('object KFire impl KRun {\n    val f: func() -> Void\n'
                  '    readonly func run() { self.f() }\n}')
    g.tops.append('var kcb: func() -> Void = func() {}')
    g.tops.append('func kfire(b: KBx) {\n    b.f()\n}')
    hold = (f'object KHold {{\n    var s: {T}\n    var o: {T}\n    init() {{\n'
            f'        self.s = {full(1)}\n        self.o = {full(2)}\n    }}\n}}')

    b = Body()
    L = Body(1)
    params, call = '', 'kscene()'
    if route == 'boxed':
        L.line(f'var ms: {T} = {full(1)}')
        L.line(f'var mo: {T} = {full(2)}')
        place, target = 'ms', 'mo' if near == 'other' else 'ms'
    elif route == 'global':
        g.tops.append(f'var gks: {T} = {full(1)}')
        g.tops.append(f'var gko: {T} = {full(2)}')
        place, target = 'gks', 'gko' if near == 'other' else 'gks'
    else:
        g.tops.append(hold)
        params, call = 'h: shared KHold', 'kscene(kh)'
        b.line('val kh = shared KHold()')
        place, target = 'h.s', 'h.o' if near == 'other' else 'h.s'
    changed = near != 'other'
    g.tag(kind, carrier, route, op, how, near or 'breaks')

    # The callee: it runs the function value it finds, then reads what it
    # was lent.
    run = {'object': ('b: KBx', 'b.f()'), 'deep': ('b: KDeep', 'b.inner.f()'),
           'list': ('fs: [func() -> Void]', 'for f in fs {\n        f()\n    }'),
           'handle': ('b: shared KBx', 'b.f()'), 'global': ('', 'kcb()'),
           'runner': ('r: KRun', 'r.run()'), 'nested': ('b: KBx', 'kfire(b)'),
           'assigns': ('', f'{target} = {fresh}')}
    if carrier == 'self':
        g.tops.append(f'object KHost {{\n    val f: func() -> Void\n'
                      f'    readonly func via(a: {T}) -> Int {{\n        self.f()\n        return {read}\n    }}\n}}')
    else:
        extra, stmt = run[carrier]
        sig = f'a: {T}' + (f', {extra}' if extra else '')
        g.tops.append(f'func kvia({sig}) -> Int {{\n    {stmt}\n    return {read}\n}}')
    if carrier != 'assigns':
        L.line(f'val mf = func() {{\n    {target} = {fresh}\n}}')
    given = {'object': 'KBx(mf)', 'deep': 'KDeep(KBx(mf))', 'list': '[mf]', 'handle': 'shared KBx(mf)',
             'runner': 'KFire(mf)', 'nested': 'KBx(mf)'}
    if carrier in given:
        L.line(f'val mc{": KRun" if carrier == "runner" else ""} = {given[carrier]}')
        use = f'kvia({place}, mc)'
    elif carrier == 'global':
        L.line('kcb = mf')
        use = f'kvia({place})'
    elif carrier == 'self':
        L.line('val mh = KHost(mf)')
        use = f'mh.via({place})'
    else:
        use = f'kvia({place})'
    L.line(f'var mwant = {want(1)}')
    if how == 'loop':
        L.line('var mi = 0')
        L.open('while mi < 3')
        L.line(f'val mgot = {use}')
        L.line('kbeat(mgot, mwant)')
        if changed:
            L.line(f'mwant = {later}')
        L.line('mi += 1')
        L.close()
    else:
        L.line(f'val mgot = {use}')
        L.line('kbeat(mgot, mwant)')
    if carrier == 'global':
        L.line('kcb = func() {}')
    L.line('return 0')
    body = '\n'.join(L.lines)
    g.tops.append(f'func kscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'kbeat({call}, 0)')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    return b


# ------------------------------------------------- operands: lent by a callee
#
# A callee lends a place of its receiver, of a `var` parameter or behind a
# handle to a call of its own while it runs a function it was given, and
# the function changes the place (#1534). The caller holds no operand that
# is changed: the fact is in the callee's list of changes (`lends`), and
# the call that knows the function compares the two.

OLEND_OBJECT = ('object OL {\n    var items: [String]\n    var other: [String]\n    var counts: [Int]\n'
                '    init() {\n        self.items = [oname(1), oname(2)]\n        self.other = [oname(3)]\n'
                '        self.counts = [1, 2, 3]\n    }\n%s}')
OLEND_METHODS = {
    # the place is lent with the parameter itself
    'direct': '    func run(f: func() -> Void) -> Int {\n        return o_after(self.items, f)\n    }\n',
    # through a method of the same object
    'chain': '    func inner(f: func() -> Void) -> Int {\n        return o_after(self.items, f)\n    }\n'
             '    func run(f: func() -> Void) -> Int {\n        return self.inner(f) + 1\n    }\n',
    # a lambda of the method runs the parameter
    'lambda': '    func run(f: func() -> Void) -> Int {\n        return o_after(self.items, func() {\n'
              '            f()\n        })\n    }\n',
    # the parameter through a `val`
    'alias': '    func run(f: func() -> Void) -> Int {\n        val g = f\n        return o_after(self.items, g)\n    }\n',
    # a built-in that runs the function for each element
    'foreach': '    func run(f: func() -> Void) -> Int {\n        var n = 0\n'
               '        self.items.forEach(func(k: String) {\n            f()\n            n += k.upper().len()\n        })\n'
               '        return n\n    }\n',
    # a lambda kept in a `val` runs the parameter, and is run by a helper
    'apply': '    func run(f: func() -> Void) -> Int {\n        val k = func() {\n            f()\n        }\n'
             '        return o_after(self.items, func() {\n            o_run(k)\n        })\n    }\n',
    # the method calls itself with the parameter
    'recur': '    func walk(f: func() -> Void, d: Int) -> Int {\n        var t = 0\n        if d > 0 {\n'
             '            t += self.walk(f, d - 1)\n        }\n        return t + o_after(self.items, f)\n    }\n'
             '    func run(f: func() -> Void) -> Int {\n        return self.walk(f, 1)\n    }\n',
    # near misses: what is lent is the method's own
    'private': '    func run(f: func() -> Void) -> Int {\n        val mine = [oname(5), oname(6)]\n'
               '        return o_after(mine, f)\n    }\n',
    'copy': '    func run(f: func() -> Void) -> Int {\n        val mine = self.items.copy()\n'
            '        return o_after(mine, f)\n    }\n',
    # numbers: one replaced where it is frees nothing
    'counts': '    func run(f: func() -> Void) -> Int {\n        return o_after_n(self.counts, f)\n    }\n',
}
# `alias`: the statement that puts the parameter somewhere, and what is given
OLEND_WAYS = {
    'val': ('val g = f', 'g'),
    'var': ('var g = f', 'g'),
    'assigned': ('var g = f\n        g = f', 'g'),
    'list': ('val g = [f]', 'g[0]'),
    'field': ('val g = OKeep(f)', 'g.cb'),
    'result': ('val g = o_same(f)', 'g'),
}
OLEND_FREE = {
    # the object behind a handle, and a `var` parameter
    'handle': 'func o_lend(b: shared OL, f: func() -> Void) -> Int {\n    return o_after(b.items, f)\n}',
    'var': 'func o_lend(var b: OL, f: func() -> Void) -> Int {\n    return o_after(b.items, f)\n}',
    'handle_far': 'func o_lend_in(b: shared OL, f: func() -> Void) -> Int {\n    return o_after(b.items, f)\n}\n'
                  'func o_lend(b: shared OL, f: func() -> Void) -> Int {\n    return o_lend_in(b, f) + 1\n}',
}


def area_operandfn(g):
    """`g.safe`: a closure kept in a place any function can write replaces
    itself while it runs; the call and the stage hold what they read.
    `g.must`: the same function value beside a String or a list the callee
    reads after it ran, which the closure frees."""
    g.family = 'operand'
    odecl(g, 'oname')
    b = Body()
    kind = 'func(String) -> Bool'
    top(g, 'func o_yes(s: String) -> Bool {\n    return s.len() > 0\n}')
    where = g.pick('global', 'global', 'field', 'shared', 'elem')
    if where in ('field', 'shared'):
        top(g, f'object OFn {{\n    var f: {kind}\n    init(f: {kind}) {{\n        self.f = f\n    }}\n}}')
    top(g, {'global': f'var o_fn: {kind} = o_yes',
            'field': 'var o_fh = OFn(o_yes)',
            'shared': 'val o_fs = shared OFn(o_yes)',
            'elem': f'var o_fl: [{kind}] = [o_yes]'}[where])
    place = {'global': 'o_fn', 'field': 'o_fh.f', 'shared': 'o_fs.f', 'elem': 'o_fl[0]'}[where]
    # a closure may not capture a list, so an element is replaced by name
    change = f'{place} = o_yes'
    if where == 'elem':
        top(g, 'func o_reset() {\n    o_fl[0] = o_yes\n}')
        change = 'o_reset()'
    brk = g.chance(0.3)
    lent = g.pick('string', 'list')
    if brk:
        top(g, 'var o_title = oname(1)' if lent == 'string' else 'var o_title = [oname(1), oname(2)]')
        change = 'o_title = oname(7)' if lent == 'string' else 'o_title = [oname(7)]'
    g.tag('fnvalue', where, *(['breaks', lent] if brk else []))
    b.line(f'val held = oname({g.k()})')
    b.line(f'{place} = func(s: String) -> Bool {{\n    {change}\n    println("{{held.upper()}}")\n'
           '    return s.len() > 3\n}')
    if brk:
        t = 'String' if lent == 'string' else '[String]'
        read = 'k.upper().len()' if lent == 'string' else 'k[0].upper().len() + k.len()'
        top(g, f'func o_beside(k: {t}, f: {kind}) -> Int {{\n    if f("name") {{\n        return {read}\n'
               '    }\n    return 0\n}')
        b.line(f'println("{{o_beside(o_title, {place})}}")')
        g.safe, g.must = False, True
        return b
    how = g.pick('call', 'filter', 'map', 'each', 'chain', 'given', 'given2')
    g.tag(how)
    b.line('val xs = [oname(1), oname(2), oname(3)]')
    if how in ('given', 'given2'):
        top(g, f'func o_run2(f: {kind}) -> Bool {{\n    val a = f(oname(5))\n    return f(oname(6)) and a\n}}')
        top(g, f'func o_run3(f: {kind}) -> Bool {{\n    return o_run2(f) and f(oname(4))\n}}')
    b.line({'call': f'println("{{{place}(oname(4))}} {{{place}(oname(5))}}")',
            'filter': f'println("{{xs.filter({place}).len()}}")',
            'map': f'println("{{xs.map({place}).len()}}")',
            'each': f'xs.filter({place}).forEach(func(s: String) {{\n    println(s)\n}})',
            'chain': f'println("{{xs.filter({place}).map({place}).len()}}")',
            'given': f'println("{{o_run2({place})}}")',
            'given2': f'println("{{o_run3({place})}}")'}[how])
    g.safe, g.must = True, False
    return b


def area_operandlent(g):
    """`g.must`: the function the caller gives changes the place the callee
    lends while it runs it. Near misses (`g.safe`): the function changes
    another field, the same field of another object, a number where it is;
    the callee lends a list of its own or a copy; the change comes after the
    call."""
    g.family = 'operand'
    odecl(g, 'oname', 'o_after')
    b = Body()
    g.tag('lent')
    where = g.pick('method', 'method', 'method', 'handle', 'var', 'handle_far', 'called')
    shape = g.pick('direct', 'direct', 'chain', 'lambda', 'alias', 'foreach', 'apply', 'recur') \
        if where == 'method' else 'direct'
    if shape == 'apply':
        odecl(g, 'o_run')
    given = g.pick('lambda', 'lambda', 'val', 'named')
    near = g.pick('field', 'object', 'private', 'copy', 'number', 'later') if g.chance(0.45) else None
    # the receiver: a local, a handle or (for a function given by name) a global
    holder = g.pick('local', 'handle') if where in ('method', 'called') else 'handle' if where != 'var' else 'local'
    # A closure kept in a `val`, and one the callee keeps in one, may not
    # capture a local that owns a list (E0328, another rule): a handle.
    if given == 'val' and holder == 'local':
        if where == 'var':
            given = 'lambda'
        else:
            holder = 'handle'
    if shape in ('alias', 'apply'):
        holder = 'handle'
    if given == 'named':
        holder = 'global'
        # a handle may name any object of its type that is on the heap, and
        # the comparison by type takes a global object for one too
        if where != 'method' and near == 'object':
            near = 'field'
    if near in ('private', 'copy', 'number') and where != 'method':
        near = 'field'
    if near == 'object' and holder == 'handle':
        # two handles of one type may name one object: compared by type
        near = 'field'
    if near in ('private', 'copy'):
        shape = near
    if near == 'number':
        shape = 'counts'
        top(g, 'func o_after_n(k: [Int], f: func() -> Void) -> Int {\n    f()\n    return k[0] + k.len()\n}')
    g.tag(where, shape, 'fn_' + given, 'in_' + holder)
    if near:
        g.tag('near_' + near)
    # `called`: the parameter is the function the method calls, with the place
    called = '    func run(f: func([String]) -> Int) -> Int {\n        return f(self.items)\n    }\n'
    method = OLEND_METHODS.get(shape, '')
    if shape == 'alias':
        # what the parameter was put in (#2148), on a stream of its own
        side = random.Random()
        side.setstate(g.rng.getstate())
        way = side.choice(sorted(OLEND_WAYS))
        setup, value = OLEND_WAYS[way]
        g.tag('way_' + way)
        if way == 'field':
            top(g, 'object OKeep {\n    val cb: func() -> Void\n}')
        elif way == 'result':
            top(g, 'func o_same(f: func() -> Void) -> func() -> Void {\n    return f\n}')
        method = method.replace('val g = f', setup).replace('self.items, g', 'self.items, ' + value)
    top(g, OLEND_OBJECT % (method if where == 'method' else called if where == 'called' else ''))
    if where not in ('method', 'called'):
        top(g, OLEND_FREE[where])
    make = {'local': 'var s = OL()', 'handle': 'val s = shared OL()', 'global': None}[holder]
    name = 's'
    if holder == 'global':
        name = 'o_ls'
        top(g, 'var o_ls = shared OL()' if where in ('handle', 'handle_far') else 'var o_ls = OL()')
        top(g, 'var o_lt = OL()')
    else:
        b.line(make)
        if near == 'object':
            b.line('var t = OL()')
    other = 'o_lt' if holder == 'global' else 't'
    change = {None: f'{name}.items = [oname(9)]',
              'field': f'{name}.other = [oname(9)]',
              'object': f'{other}.items = [oname(9)]',
              'private': f'{name}.items = [oname(9)]',
              'copy': f'{name}.items = [oname(9)]',
              'number': f'{name}.counts[0] = 40',
              'later': 'hits += 1'}[near]
    if near == 'later':
        if given == 'named':
            top(g, 'var hits = 0')
        else:
            b.line('var hits = 0')
    head, tail = ('func() {', '}')
    if where == 'called':
        head, tail = ('func(k: [String]) -> Int {', '    return k[0].upper().len() + k.len()\n}')
    if given == 'lambda':
        fn = f'{head}\n    {change}\n{tail}'
    elif given == 'val':
        b.line(f'val cb = {head}\n    {change}\n{tail}')
        fn = 'cb'
    else:
        top(g, f'func o_lchange{head[4:]}\n    {change}\n{tail}')
        fn = 'o_lchange'
    call = f'{name}.run({fn})' if where in ('method', 'called') else f'o_lend({name}, {fn})'
    b.line(f'val total = {call}')
    if near == 'later':
        b.line(f'{name}.items = [oname(9)]')
    b.line(f'println("{{total}} {{{name}.items.len()}} {{{name}.other.len()}} {{{name}.counts[0]}}")')
    g.safe = near is not None
    g.must = near is None
    return b


def area_forkept(g):
    """The variable of a `for` loop, or a part of it, lent by value to a
    function of the program or matched, while the element the variable
    copied is replaced (#2136). The variable is the bytes of the element,
    so the keep of the operand and the hold of the subject are taken on the
    element. A default build accepts the program and the run reads what
    the element held when the iteration started.

    `kind` is what the list holds: a recursive enum (`tree`), an object
    that holds one (`grove`), a `String` (`str`), an interface value
    (`iface`, in an array of fixed size only: an element of a list of
    interface values has no one address, #2033). `place` is the list: a
    global list (`global`), a global array of fixed size (`fixed`), a list
    in a global object, with the loop in the scenario (`field`) or in a
    method of the object (`method`), a list behind a `shared` handle
    (`handle`), a list parameter given the global (`param`), a list in an
    element of a global list, in a loop inside the loop over that one
    (`inner`). `shape` is what is done with the variable: lent whole
    (`lent`), a part of it lent (`part`), matched with an arm that reads
    its payload after the change (`match`), a part of it matched
    (`matchpart`). `route` is who replaces the element: the callee itself
    (`assigns`), a function it calls (`callee2`), a function value given
    beside the operand (`given`), a function value kept in a global
    (`global`). `out` is how the arm ends in the first round: `none`,
    `continue`, `break`.

    Only the element of the round is replaced, and the variable is not
    read again after the call: a later read of it, and a later round of a
    loop over an array of fixed size, which is read from a copy, are the
    part of #2136 that a keep at the call does not reach.

    Every program checks what was read against what the element held, and
    the test runs it under valgrind (PF_BORROW_MEMCHECK): a read of freed
    memory, a leak and a wrong value all fail. Near miss (`g.safe`): the
    twin list is changed (`other`)."""
    g.family = 'carried'
    kind = g.pick('tree', 'tree', 'tree', 'grove', 'grove', 'str', 'iface')
    place = g.pick('global', 'global', 'fixed', 'field', 'method', 'handle', 'param', 'inner')
    if kind == 'iface':
        place = 'fixed'
    shapes = ['lent', 'lent']
    if kind == 'grove':
        shapes += ['part', 'part', 'matchpart']
    if kind == 'tree':
        shapes += ['match', 'match']
    shape = g.pick(*shapes)
    route = g.pick('assigns', 'assigns', 'callee2', 'given', 'global')
    if shape in ('match', 'matchpart') and route == 'given':
        route = 'callee2'
    out = g.pick('none', 'none', 'continue', 'break') if shape in ('match', 'matchpart') else 'none'
    near = g.pick(None, None, None, 'other')

    T = {'tree': 'FTree', 'grove': 'FGrove', 'str': 'String', 'iface': 'FShow'}[kind]

    def full(k):
        if kind == 'tree':
            return f'FTree.Fork(FTree.Leaf("ab".repeat({20 + k})), FTree.Leaf("c"))'
        if kind == 'grove':
            return f'FGrove(FTree.Fork(FTree.Leaf("ab".repeat({20 + k})), FTree.Leaf("c")), {k})'
        if kind == 'str':
            return f'"ab".repeat({20 + k})'
        return f'FLab(1, [{k}, 2, 3])'

    def want(k):
        if kind == 'tree':
            return 2 * (20 + k) + 1
        if kind == 'grove':
            return 2 * (20 + k) + 1 + (k if shape == 'lent' else 0)
        if kind == 'str':
            return 2 * (20 + k)
        return k

    g.tops.append('enum FTree {\n    Leaf(String),\n    Fork(FTree, FTree)\n}')
    g.tops.append('object FGrove {\n    val t: FTree\n    val n: Int\n}')
    g.tops.append('interface FShow {\n    readonly func first() -> Int\n}')
    g.tops.append('object FLab impl FShow {\n    val n: Int\n    val parts: [Int]\n'
                  '    readonly func first() -> Int { return self.parts[0] }\n}')
    g.tops.append('func ftree(t: FTree) -> Int {\n    match t {\n'
                  '        FTree.Leaf(s) -> { return s.len() }\n'
                  '        FTree.Fork(l, r) -> { return ftree(l) + ftree(r) }\n    }\n}')
    g.tops.append('var fnone: [Int] = []')
    g.tops.append('func fbeat(n: Int, want: Int) {\n    if n != want {\n        println("{fnone[5]}")\n    }\n}')
    g.tops.append('var fat: Int = 0')
    g.tops.append('var fcb: func() -> Void = func() {}')

    three = f'[{full(1)}, {full(2)}, {full(3)}]'
    LT = f'[{T}; 3]' if place == 'fixed' else f'[{T}]'
    # where the list is, as the code that replaces the element names it
    # (`far`, `far_twin`), and as the loop names it (`here`)
    b = Body()
    L = Body(1)
    params, call = '', 'fscene()'
    if place in ('global', 'fixed', 'param'):
        g.tops.append(f'var fxs: {LT} = {three}')
        g.tops.append(f'var fys: {LT} = {three}')
        far, far_twin, here = 'fxs', 'fys', 'fxs'
        if place == 'param':
            params, call, here = f'xs: {LT}', 'fscene(fxs)', 'xs'
    elif place in ('field', 'method', 'handle'):
        g.tops.append('var fbook_methods: Int = 0')
        book = (f'object FBook {{\n    var items: {LT}\n    var quiet: {LT}\n    init() {{\n'
                f'        self.items = {three}\n        self.quiet = {three}\n    }}\n%s}}')
        if place == 'handle':
            g.tops.append(book % '')
            g.tops.append('var fbook: shared FBook = shared FBook()')
            params, call = 'h: shared FBook', 'fscene(fbook)'
            far, far_twin, here = 'fbook.items', 'fbook.quiet', 'h.items'
        else:
            far, far_twin = 'fbook.items', 'fbook.quiet'
            here = 'self.items' if place == 'method' else 'fbook.items'
    else:
        g.tops.append(f'object FRow {{\n    var cells: {LT}\n    var quiet: {LT}\n    init() {{\n'
                      f'        self.cells = {three}\n        self.quiet = {three}\n    }}\n}}')
        g.tops.append('var frows: [FRow] = [FRow(), FRow()]')
        g.tops.append('var frow: Int = 0')
        far, far_twin, here = 'frows[frow].cells', 'frows[frow].quiet', 'r.cells'
    target = far_twin if near == 'other' else far
    change = f'{target}[fat] = {full(50)}'
    g.tag('for', kind, place, shape, route, out, near or 'breaks')

    # what the callee reads of what it is lent
    PT = 'FTree' if shape == 'part' else T
    read = {'FTree': 'ftree(a)', 'FGrove': 'ftree(a.t) + a.n', 'String': 'a.len()',
            'FShow': 'a.first()'}[PT]
    g.tops.append(f'func fchange() {{\n    {change}\n}}')
    g.tops.append('func fchange2() {\n    fchange()\n}')
    stmt = {'assigns': change, 'callee2': 'fchange2()', 'given': 'f()', 'global': 'fcb()'}[route]
    sig = f'a: {PT}' + (', f: func() -> Void' if route == 'given' else '')
    g.tops.append(f'func fvia({sig}) -> Int {{\n    {stmt}\n    return {read}\n}}')

    def loop(B, v):
        """the loop over `here` with variable `v`, in body B"""
        B.open(f'for {v} in {here}')
        B.line('val fk = fat + 1')
        if shape in ('lent', 'part'):
            arg = f'{v}.t' if shape == 'part' else v
            if route == 'given':
                B.line(f'val fgot = fvia({arg}, func() {{\n    {change}\n}})')
            else:
                B.line(f'val fgot = fvia({arg})')
            B.line(f'fbeat(fgot, {want("fk") if False else "fwant(fk)"})')
            B.line('fat += 1')
        else:
            subj = f'{v}.t' if shape == 'matchpart' else v
            B.open(f'match {subj}')
            B.open('FTree.Fork(fl, fr) ->')
            B.line({'assigns': 'fchange()', 'callee2': 'fchange2()', 'global': 'fcb()'}[route])
            B.line('fat += 1')
            B.line('fbeat(ftree(fl) + ftree(fr), fwant(fk))')
            if out == 'continue':
                B.line('if fk == 1 {\n    continue\n}')
            elif out == 'break':
                B.line('if fk == 2 {\n    break\n}')
            B.line('fbeat(ftree(fr), 1)')
            B.close()
            B.line('FTree.Leaf(fs) -> { fbeat(0, 1) }')
            B.close()
        B.close()

    # the number a value built from k gives back, as the program computes it
    base = {'tree': '2 * (20 + k) + 1', 'grove': '2 * (20 + k) + 1' + (' + k' if shape == 'lent' else ''),
            'str': '2 * (20 + k)', 'iface': 'k'}[kind]
    g.tops.append(f'func fwant(k: Int) -> Int {{\n    return {base}\n}}')

    if route == 'global':
        L.line('fcb = func() {\n    fchange()\n}')
    L.line('fat = 0')
    if place == 'inner':
        L.line('frow = 0')
        L.open('for r in frows')
        L.line('fat = 0')
        loop(L, 'x')
        L.line('frow += 1')
        L.close()
    elif place == 'method':
        M = Body(2)
        loop(M, 'x')
        g.tops.append((f'object FBook {{\n    var items: {LT}\n    var quiet: {LT}\n    init() {{\n'
                       f'        self.items = {three}\n        self.quiet = {three}\n    }}\n'
                       '    func walk() {\n' + '\n'.join(M.lines) + '\n    }\n}'))
        g.tops.append('var fbook: FBook = FBook()')
        L.line('fbook.walk()')
    else:
        if place == 'field':
            g.tops.append(f'object FBook {{\n    var items: {LT}\n    var quiet: {LT}\n    init() {{\n'
                          f'        self.items = {three}\n        self.quiet = {three}\n    }}\n}}')
            g.tops.append('var fbook: FBook = FBook()')
        loop(L, 'x')
    if route == 'global':
        L.line('fcb = func() {}')
    L.line('return 0')
    g.tops.append(f'func fscene({params}) -> Int {{\n' + '\n'.join(L.lines) + '\n}')
    b.line(f'fbeat({call}, 0)')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    return b


def area_ifaceowned(g):
    """An interface value lent by value to an operation while code the
    operation runs changes it where it is (#2032): a method of the
    interface that changes its receiver replaces a part of the value or
    grows a buffer it owns. Nothing is released at the place, so the hold
    of the place (#2023) parks nothing: the hold keeps what the value
    owns, a counted part by a retain and a buffer by a pin.

    `part` is what the value owns. Counted (`KEPT`): a String (`str`), an
    optional one (`optstr`), a handle (`handle`), a function value (`fn`),
    a String in an object it holds (`obj`), in a tuple (`tuple`), in the
    payload of an enum (`enum`), in an interface value it holds
    (`nested`). The program runs to its end and the callee read what it
    was lent. Buffers: a list (`list`), a map, a set, an optional list
    (`optlist`), a list in an object (`objlist`), in the payload of an enum
    (`enumlist`), in an interface value it holds (`nestedlist`), a box.
    The change moves or frees the buffer and the run stops at the pin.

    `site`, `route` and `kind` are those of area_ifaceheld (an argument, a
    type match, a receiver that is given the value, an argument before a
    later one that runs the change; a local a closure shares, a global, a
    field behind a handle, an element of a fixed array; plain only, see
    below). `how`: the change alone (`inplace`), or the change and then
    a replacement of the whole value (`inthen`: the parts are retained and
    the value is parked). In a loop of three rounds each round reads what
    the round before left.

    Near misses (`g.safe`, run to the end): the change is of another place
    of the same type (`other`), or of a buffer it leaves where it is
    (`within`, a list: an element is written). Since #2384 the second is
    stopped where the operation reads a copy of the value (`a value that
    is in use was changed`: the copy would show the number as it was and
    the list as it is), and so is a change that grows a list, a map or a
    set, before the pin is asked.

    `size` (#2088): the variant that owns the part is `small`, or `large`
    beside the other implementor and so kept behind a pointer. The callee
    is given a copy of the cell and the numbers are those of a small one.

    The test runs every program under valgrind (PF_BORROW_MEMCHECK): a
    read of freed memory, a leak, a wrong number, a run that goes on past
    a buffer that moved and a stop where nothing moved all fail."""
    g.family = 'ifaceowned'
    KEPT = ('str', 'optstr', 'handle', 'fn', 'obj', 'tuple', 'enum', 'nested')
    BUFS = ('list', 'map', 'set', 'optlist', 'objlist', 'enumlist', 'nestedlist', 'box')
    part = g.pick(*(KEPT + BUFS))
    kind = g.pick('plain', 'plain', 'plain', 'opt')
    site = g.pick('arg', 'arg', 'match', 'recv', 'later')
    route = g.pick('boxed', 'boxed', 'global', 'field', 'fixed')
    how = g.pick('inplace', 'inplace', 'inthen')
    rounds = g.pick('direct', 'direct', 'loop')
    near = g.pick(None, None, None, 'other', 'within')
    if near == 'within' and part != 'list':
        near = 'other'
    # The size of the variant that owns the part (#2088): beside `ODot`,
    # which is one Int, a `large` one is kept behind a pointer. The callee
    # is given a copy of that cell and reads what it was lent, as it does
    # for a small variant. Drawn from a copy of the stream, so the programs
    # of the seeds are the ones they were before the size was drawn.
    side = random.Random()
    side.setstate(g.rng.getstate())
    size = side.choice(('small', 'small', 'large'))
    if kind == 'opt':
        # The change in place needs the optional narrowed where the closure
        # runs, and a null check narrows neither a global `var` (#1588) nor
        # a `var` a closure captures (#1672); a field behind a handle and
        # an element of a fixed array are not narrowed for a method that
        # changes its receiver either. The draw is kept and writes the
        # plain value.
        kind = 'plain'

    opt = kind == 'opt'
    T = 'OShow?' if opt else 'OShow'
    text = lambda e: f'"y".repeat(40 + {e})'
    # the field, how `init(k)` fills it, the number a value built from k
    # gives back, the change by `bump(k)`, declarations
    decl = []
    if part == 'str':
        field, init, read, bump = 'var s: String', f'self.s = {text("k")}', \
            'return self.s.len() - 40', f'self.s = {text("k")}'
    elif part == 'optstr':
        field, init, bump = 'var s: String?', f'self.s = {text("k")}', f'self.s = {text("k")}'
        read = 'val t = self.s\n        if t != null {\n            return t.len() - 40\n        }\n        return -1'
    elif part == 'handle':
        decl.append('object OCell {\n    val v: Int\n    val pad: [Int]\n}')
        field, init, read, bump = 'var h: shared OCell', 'self.h = shared OCell(k, [k, k])', \
            'return self.h.v', 'self.h = shared OCell(k, [k])'
    elif part == 'fn':
        field, init, read, bump = 'var f: func() -> Int', 'self.f = func() -> Int { return k }', \
            'return self.f()', 'self.f = func() -> Int { return k }'
    elif part == 'obj':
        decl.append('object OTag {\n    var name: String\n    init(k: Int) {\n'
                    f'        self.name = {text("k")}\n    }}\n}}')
        field, init, read = 'var o: OTag', 'self.o = OTag(k)', 'return self.o.name.len() - 40'
        bump = g.pick(f'self.o.name = {text("k")}', 'self.o = OTag(k)')
    elif part == 'tuple':
        field, init, bump = 'var p: (Int, String)', f'self.p = (k, {text("k")})', f'self.p = (k, {text("k")})'
        read = 'val (a, b) = self.p\n        return b.len() - 40 + a - a'
    elif part == 'enum':
        decl.append('enum ONote {\n    Text(String),\n    Num(Int),\n}')
        field, init = 'var e: ONote', f'self.e = ONote.Text({text("k")})'
        read = ('match self.e {\n            ONote.Text(t) -> return t.len() - 40\n'
                '            ONote.Num(m) -> return m\n        }\n        return -1')
        bump = g.pick(f'self.e = ONote.Text({text("k")})', 'self.e = ONote.Num(k)')
    elif part == 'nested':
        decl.append('interface OInner {\n    readonly func size() -> Int\n}')
        decl.append('object OWord impl OInner {\n    val w: String\n'
                    '    readonly func size() -> Int { return self.w.len() - 40 }\n}')
        decl.append('object ONum impl OInner {\n    val m: Int\n'
                    '    readonly func size() -> Int { return self.m }\n}')
        field, init, read = 'var t: OInner', f'self.t = OWord({text("k")})', 'return self.t.size()'
        bump = g.pick(f'self.t = OWord({text("k")})', 'self.t = ONum(k)')
    elif part == 'list':
        field, init, read = 'var parts: [Int]', 'self.parts = [k, 2, 3]', 'return self.parts[0]'
        bump = g.pick('for i in range(64) {\n            self.parts.push(k + i)\n        }',
                      'self.parts = [k, k, k, k, k, k, k, k, k]')
        if near == 'within':
            bump = 'self.parts[1] = k'
    elif part == 'map':
        field, init = 'var m: Map[Int, Int]', 'self.m = Map[Int, Int]()\n        self.m.put(0, k)'
        read = 'return self.m.get_or(0, -1)'
        bump = 'for i in range(64) {\n            self.m.put(i + 1, k)\n        }\n        self.m.put(0, k)'
    elif part == 'set':
        field, init = 'var m: Set[Int]', 'self.m = Set[Int]()\n        self.m.add(k)'
        read = 'if self.m.has(self.n) {\n            return self.n\n        }\n        return -1'
        bump = 'for i in range(64) {\n            self.m.add(k + i + 100)\n        }'
    elif part == 'optlist':
        field, init, bump = 'var parts: [Int]?', 'self.parts = [k, 2, 3]', \
            'self.parts = [k, k, k, k, k, k, k, k, k]'
        read = 'if self.parts != null {\n            return self.parts[0]\n        }\n        return -1'
    elif part == 'objlist':
        decl.append('object OBag {\n    var xs: [Int]\n    init(k: Int) {\n        self.xs = [k, 2, 3]\n    }\n}')
        field, init, read = 'var o: OBag', 'self.o = OBag(k)', 'return self.o.xs[0]'
        bump = g.pick('for i in range(64) {\n            self.o.xs.push(k + i)\n        }', 'self.o = OBag(k)')
    elif part == 'enumlist':
        decl.append('enum OMany {\n    Many([Int]),\n    One(Int),\n}')
        field, init = 'var e: OMany', 'self.e = OMany.Many([k, 2, 3])'
        read = ('match self.e {\n            OMany.Many(xs) -> return xs[0]\n'
                '            OMany.One(m) -> return m\n        }\n        return -1')
        bump = 'self.e = OMany.One(k)'
    elif part == 'nestedlist':
        decl.append('interface OInner {\n    readonly func size() -> Int\n}')
        decl.append('object ORow impl OInner {\n    val xs: [Int]\n'
                    '    readonly func size() -> Int { return self.xs[0] }\n}')
        decl.append('object ONum impl OInner {\n    val m: Int\n'
                    '    readonly func size() -> Int { return self.m }\n}')
        field, init, read, bump = 'var t: OInner', 'self.t = ORow([k, 2, 3])', 'return self.t.size()', \
            'self.t = ONum(k)'
    else:
        decl.append('object OPay {\n    val v: Int\n}')
        field, init, read, bump = 'var b: Box[OPay]', 'self.b = Box[OPay](OPay(k))', \
            'return self.b.unwrap().v', 'self.b = Box[OPay](OPay(k))'
    stops = part in BUFS and near is None

    for x in decl:
        g.tops.append(x)
    g.tops.append('interface OShow {\n    readonly func first() -> Int\n'
                  '    readonly func first_after(f: func() -> Void) -> Int\n    func bump(k: Int)\n}')
    pad = range(9) if size == 'large' else ()
    pad_fields = ''.join(f'    val q{i}: Int\n' for i in pad)
    pad_init = ''.join(f'        self.q{i} = {i}\n' for i in pad)
    g.tops.append(f'object OLab impl OShow {{\n    val n: Int\n{pad_fields}    {field}\n    init(k: Int) {{\n'
                  f'        self.n = k\n{pad_init}        {init}\n    }}\n'
                  f'    readonly func first() -> Int {{\n        {read}\n    }}\n'
                  '    readonly func first_after(f: func() -> Void) -> Int {\n        f()\n'
                  f'        {read}\n    }}\n'
                  f'    func bump(k: Int) {{\n        {bump}\n    }}\n}}')
    g.tops.append('object ODot impl OShow {\n    val n: Int\n'
                  '    readonly func first() -> Int { return self.n }\n'
                  '    readonly func first_after(f: func() -> Void) -> Int {\n        f()\n'
                  '        return self.n\n    }\n    func bump(k: Int) {}\n}')
    g.tops.append('var onone: [Int] = []')
    g.tops.append('func obeat(n: Int, want: Int) {\n    if n != want {\n        println("{onone[5]}")\n    }\n}')
    g.tops.append('func orun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('func ocall(f: func() -> Void) -> Int {\n    f()\n    return 0\n}')
    if site == 'match':
        g.tops.append('func oread(a: OShow, f: func() -> Void) -> Int {\n    match a {\n'
                      '        OLab(l) -> {\n            orun(f)\n            return l.first()\n        }\n'
                      '        ODot(d) -> {\n            orun(f)\n            return d.n\n        }\n    }\n'
                      '    return 0\n}')
    else:
        g.tops.append('func oread(a: OShow, f: func() -> Void) -> Int {\n    orun(f)\n    return a.first()\n}')
    g.tops.append('func oread_opt(a: OShow?, f: func() -> Void) -> Int {\n    if a != null {\n'
                  '        return oread(a, f)\n    }\n    orun(f)\n    return -1\n}')
    g.tops.append('func opair(a: OShow, n: Int) -> Int {\n    return a.first() + n\n}')
    hold = ('object OHold {\n    var s: ' + T + '\n    var o: ' + T + '\n    init() {\n'
            '        self.s = OLab(1)\n        self.o = OLab(2)\n    }\n}')

    b = Body()
    L = Body(1)
    params, call = '', 'oscene()'
    if route == 'boxed':
        L.line(f'var ms: {T} = OLab(1)')
        L.line(f'var mo: {T} = OLab(2)')
        place, target = 'ms', 'mo' if near == 'other' else 'ms'
    elif route == 'global':
        g.tops.append(f'var gos: {T} = OLab(1)')
        g.tops.append(f'var goo: {T} = OLab(2)')
        place, target = 'gos', 'goo' if near == 'other' else 'gos'
    elif route == 'field':
        g.tops.append(hold)
        params, call = 'a: shared OHold', 'oscene(oh)'
        b.line('val oh = shared OHold()')
        place, target = 'a.s', 'a.o' if near == 'other' else 'a.s'
    else:
        g.tops.append(f'var gof: [{T}; 2] = [OLab(1), OLab(2)]')
        place, target = 'gof[0]', 'gof[1]' if near == 'other' else 'gof[0]'
    change = [f'if {target} != null {{', f'    {target}.bump(50)', '}'] if opt else [f'{target}.bump(50)']
    if how == 'inthen':
        change.append(f'{target} = ODot(50)')
    L.line('val mf = func() {\n' + '\n'.join('    ' + x for x in change) + '\n}')
    changed = near != 'other'
    # what a read of the place gives after the change
    later = 50 if (how == 'inthen' or near != 'within') else 1
    g.tag(part, kind, site, route, how, rounds, near or 'breaks', size)

    if site == 'recv':
        use = f'{place}.first_after(mf)'
    elif site == 'later':
        use = f'opair({place}, ocall(mf))'
    elif opt:
        use = f'oread_opt({place}, mf)'
    else:
        use = f'oread({place}, mf)'
    L.line('var mwant = 1')
    if rounds == 'loop':
        L.line('var mi = 0')
        L.open('while mi < 3')
        L.line(f'obeat({use}, mwant)')
        if changed:
            L.line(f'mwant = {later}')
        L.line('mi += 1')
        L.close()
    else:
        L.line(f'obeat({use}, mwant)')
    L.line('return 0')
    body = '\n'.join(L.lines)
    g.tops.append(f'func oscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'obeat({call}, 0)')
    b.line('println("done")')
    g.safe = not stops
    g.must = False
    g.expect = 'stop' if stops else 'kept'
    return b


def area_boxheld(g):
    """The programs of area_partsheld with an object that also owns a
    `Box` (#2319). Such an object is not copied for a call and its
    parameter borrows it through a pointer; the callee is given the address
    of the bytes the object had when the operand was evaluated, with what
    they own kept, where the place may be written while the operation
    runs. `kind` is an object that owns a list, a map, a set or a list in
    an object it holds, or an optional object. Two changes are added:
    `number`, a number of the object written where it is (the run goes on
    and the callee read the number the object had when it was lent; in a
    loop each round reads what the round before left), and `box`, the Box
    replaced (the run stops at the pin of its cell)."""
    return area_partsheld(g, boxed=True)


def area_boxbehind(g):
    """The programs of area_boxheld whose receiver is not a place of the
    caller but the object behind a `shared` handle or a pointer, or a
    `heap` binding (#2419). The method borrows the receiver through a
    pointer, and given the address the handle holds it read what the later
    operand or the function value left there. The object is read where the
    receiver is evaluated and kept like any other operand.

    `route`: a `shared` handle in a variable (`handle`), in a field of an
    object behind a handle (`handlefield`), a `*T` parameter that points
    at a global (`pointer`), a `heap` binding (`heap`), which is also
    given as an argument. The other routes are receivers only: a handle
    and a pointer are no argument for a parameter that takes the object.
    The change is made by a closure. `whole` through a handle puts
    another handle in the variable: the object that was named is kept
    until the call returns and the next round reads the new one."""
    return area_partsheld(g, boxed=True, behind=True)


def area_partsheld(g, boxed=False, behind=False):
    """An operand that may not be copied implicitly, given by value while
    a later operand of the same operation, or a function value given
    beside it, changes it (#2165). The operation is given the bytes of the
    place, and nothing kept an object that owns a list, a map or a set or
    holds an interface value, a set, or an optional list or map: the callee
    read what the later operand freed. What the operand owns is now kept
    while the later operands run, a counted part by a retain and a buffer
    by a pin.

    `kind` is the operand: an object that owns a list (`objlist`), a map,
    a set, a list in an object it holds (`nested`), an interface value
    whose implementor owns a list (`objiface`), an optional one
    (`objoptiface`); an optional object that owns a list (`optobj`); a set,
    an optional list, an optional map. Every object also owns a String.

    `site`: an argument before the one that runs the change (`arg`), the
    receiver of a method that is given the value (`recv`), an argument
    beside a function value the callee runs before it reads (`given`), and
    the receiver beside one (`recvgiven`). `via`: the change is made by a
    closure, or by a function that is given the place for a `var`
    parameter. `route` is the place: a local, a global, a field behind a
    handle, an element of a list, an element of a fixed array.

    `change`: the buffer is replaced or grown (`buffer`) or the whole
    value is replaced (`whole`): the run stops at the pin. The String is
    replaced (`counted`): the run goes on and the callee read the String
    it was lent. An element is written where it is (`within`): the callee
    would read it beside the numbers the object had when it was lent, so
    the run stops at that statement (#2876). Near misses, which run to the
    end: another place of the same type is changed (`other`), the later
    operand only reads (`reads`). In a loop of three
    rounds each round reads what the round before left.

    The test runs every program under valgrind (PF_BORROW_MEMCHECK): a
    read of freed memory, a leak, a wrong number, a run that goes on past
    a buffer that was freed and a stop where nothing was freed all fail."""
    g.family = 'partsheld'
    OBJ = ('objlist', 'objmap', 'objset', 'nested', 'objiface', 'objoptiface')
    kind = g.pick(*(OBJ + ('objlist', 'optobj', 'set', 'optlist', 'optmap')))
    site = g.pick('arg', 'arg', 'recv', 'recv', 'given', 'recvgiven')
    via = g.pick('closure', 'varparam')
    route = g.pick('local', 'local', 'global', 'field', 'elem', 'fixed')
    change = g.pick('buffer', 'buffer', 'whole', 'counted', 'counted', 'within', 'other', 'reads')
    rounds = g.pick('direct', 'direct', 'loop')
    if boxed:
        # (drawn after the choices above; an object that holds an interface
        # value beside the Box is lent where the caller keeps it)
        if kind not in ('objlist', 'objmap', 'objset', 'nested', 'optobj'):
            kind = g.pick('objlist', 'objmap', 'objset', 'nested')
        change = g.pick(change, change, 'number', 'number', 'box')
        if kind == 'optobj' and change in ('number', 'box'):
            change = 'whole'
    if behind:
        # (drawn after every choice above)
        route = g.pick('handle', 'handle', 'handlefield', 'pointer', 'pointer', 'heap', 'heap')
        if kind == 'optobj':
            kind = g.pick('objlist', 'objmap', 'objset', 'nested')
        via = 'closure'
        if route != 'heap':
            site = {'arg': 'recv', 'given': 'recvgiven'}[site] if site in ('arg', 'given') else site
        if route == 'heap' and change in ('whole', 'other'):
            change = g.pick('number', 'box', 'counted')
        if change == 'reads':
            via = 'closure'
    is_obj = kind in OBJ
    if not is_obj:
        site = {'recv': 'arg', 'recvgiven': 'given'}.get(site, site)
        if route in ('elem', 'fixed'):
            route = 'global'
        if change in ('counted', 'within'):
            change = 'whole' if change == 'counted' else 'other'
        if kind != 'set' and change == 'buffer':
            change = 'whole'    # an optional is replaced whole
    if change == 'within' and kind not in ('objlist', 'nested'):
        change = 'other'
    if behind and route == 'heap' and change in ('whole', 'other'):
        change = 'reads'    # a `heap` binding is not assigned
    if site in ('given', 'recvgiven') or change == 'reads':
        via = 'closure'

    text = lambda e: f'"y".repeat(40 + {e})'
    # the buffer field of the object: its declaration, how init(k) fills
    # it, the number it gives back, and the changes of place X
    decl = []
    if kind in ('objlist', 'optobj'):
        field, init, buf = 'var parts: [Int]', 'self.parts = [k, 2, 3]', 'r = self.parts[0]'
        grow = lambda X: g.pick(f'for i in range(64) {{\n    {X}.parts.push(i)\n}}',
                                f'{X}.parts = [5, 5, 5, 5, 5, 5, 5, 5, 5]')
        within = lambda X: f'{X}.parts[1] = 7'
    elif kind == 'objmap':
        field, init = 'var m: Map[Int, Int]', 'self.m = Map[Int, Int]()\n        self.m.put(0, k)'
        buf = 'r = self.m.get_or(0, -1)'
        grow = lambda X: g.pick(f'for i in range(64) {{\n    {X}.m.put(i + 1, 5)\n}}',
                                f'{X}.m = Map[Int, Int]()')
    elif kind == 'objset':
        field, init = 'var m: Set[Int]', 'self.m = Set[Int]()\n        self.m.add(k)'
        buf = 'if self.m.has(self.n) {\n            r = self.n\n        }'
        grow = lambda X: g.pick(f'for i in range(64) {{\n    {X}.m.add(i + 100)\n}}',
                                f'{X}.m = Set[Int]()')
    elif kind == 'nested':
        decl.append('object PIn {\n    var xs: [Int]\n    init(k: Int) {\n        self.xs = [k, 2, 3]\n    }\n}')
        field, init, buf = 'var o: PIn', 'self.o = PIn(k)', 'r = self.o.xs[0]'
        grow = lambda X: g.pick(f'{X}.o.xs = [5, 5, 5, 5, 5, 5, 5, 5, 5]', f'{X}.o = PIn(5)')
        within = lambda X: f'{X}.o.xs[1] = 7'
    elif kind in ('objiface', 'objoptiface'):
        decl.append('interface PInner {\n    readonly func size() -> Int\n}')
        decl.append('object PRow impl PInner {\n    val xs: [Int]\n'
                    '    readonly func size() -> Int { return self.xs[0] }\n}')
        decl.append('object PNum impl PInner {\n    val m: Int\n'
                    '    readonly func size() -> Int { return self.m }\n}')
        if kind == 'objiface':
            field, init, buf = 'var t: PInner', 'self.t = PRow([k, 2, 3])', 'r = self.t.size()'
            grow = lambda X: f'{X}.t = PNum(5)'
        else:
            field, init = 'var t: PInner?', 'self.t = PRow([k, 2, 3])'
            buf = 'if self.t != null {\n            r = self.t.size()\n        }'
            grow = lambda X: f'{X}.t = null'
    for x in decl:
        g.tops.append(x)
    g.tops.append('var pnone: [Int] = []')
    g.tops.append('var pseen: Int = 0')
    g.tops.append('func pbeat(n: Int, want: Int) {\n    if n != want {\n        println("{pnone[5]}")\n    }\n}')
    g.tops.append('func prun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('func pcall(f: func() -> Void) -> Int {\n    f()\n    return 0\n}')
    if is_obj or kind == 'optobj':
        body = f'var r = -1\n        {buf}\n        return r * 1000 + self.s.upper().len() - 40'
        if boxed:
            # `count` starts as `n`: 7 for each time it was raised
            body += ' + (self.count - self.n) * 7'
            field += '\n    var count: Int\n    var cell: Box[Int]'
            init += '\n        self.count = k\n        self.cell = Box[Int](k)'
        g.tops.append(f'object PBag {{\n    val n: Int\n    var s: String\n    {field}\n    init(k: Int) {{\n'
                      f'        self.n = k\n        self.s = {text("k")}\n        {init}\n    }}\n'
                      f'    readonly func first() -> Int {{\n        {body}\n    }}\n'
                      f'    readonly func first_plus(n: Int) -> Int {{\n        {body} + n\n    }}\n'
                      '    readonly func first_after(f: func() -> Void) -> Int {\n        f()\n'
                      f'        {body}\n    }}\n}}')
    if is_obj:
        T, make, read = 'PBag', (lambda k: f'PBag({k})'), 'return a.first() + n'
        whole = lambda X: f'{X} = PBag(50)'
        counted = lambda X: f'{X}.s = {text(50)}'
    elif kind == 'optobj':
        T, make = 'PBag?', (lambda k: f'PBag({k})')
        read = 'if a != null {\n        return a.first() + n\n    }\n    return -1'
        whole = lambda X: f'{X} = null'
    elif kind == 'set':
        g.tops.append('func pmake(k: Int) -> Set[Int] {\n    var m = Set[Int]()\n    m.add(k)\n    return m\n}')
        T, make = 'Set[Int]', (lambda k: f'pmake({k})')
        read = 'if a.has(1) {\n        return 1001 + n\n    }\n    return 2002 + n'
        whole = lambda X: f'{X} = pmake(50)'
        grow = lambda X: f'for i in range(64) {{\n    {X}.add(i + 100)\n}}'
    elif kind == 'optlist':
        T, make = '[Int]?', (lambda k: f'[{k}, 2, 3]')
        read = 'if a != null {\n        return a[0] * 1001 + n\n    }\n    return -1'
        whole = lambda X: g.pick(f'{X} = null', f'{X} = [5, 5, 5, 5, 5, 5, 5, 5, 5]')
    else:
        g.tops.append('func pmake(k: Int) -> Map[Int, Int] {\n    var m = Map[Int, Int]()\n'
                      '    m.put(0, k)\n    return m\n}')
        T, make = 'Map[Int, Int]?', (lambda k: f'pmake({k})')
        read = 'if a != null {\n        return a.get_or(0, -1) * 1001 + n\n    }\n    return -1'
        whole = lambda X: f'{X} = null'
    g.tops.append(f'func pread(a: {T}, n: Int) -> Int {{\n    {read}\n}}')
    g.tops.append(f'func pafter(a: {T}, f: func() -> Void) -> Int {{\n    prun(f)\n    return pread(a, 0)\n}}')

    b = Body()
    L = Body(1)
    params, call = '', 'pscene()'
    if route == 'local':
        L.line(f'var ms: {T} = {make(1)}')
        L.line(f'var mo: {T} = {make(2)}')
        place, twin = 'ms', 'mo'
    elif route == 'global':
        g.tops.append(f'var gps: {T} = {make(1)}')
        g.tops.append(f'var gpo: {T} = {make(2)}')
        place, twin = 'gps', 'gpo'
    elif route == 'field':
        g.tops.append(f'object PHold {{\n    var s: {T}\n    var o: {T}\n    init() {{\n'
                      f'        self.s = {make(1)}\n        self.o = {make(2)}\n    }}\n}}')
        params, call = 'a: shared PHold', 'pscene(ph)'
        b.line('val ph = shared PHold()')
        place, twin = 'a.s', 'a.o'
    elif route == 'elem':
        g.tops.append(f'var gpl: [{T}] = []')
        b.line(f'gpl.push({make(1)})')
        b.line(f'gpl.push({make(2)})')
        place, twin = 'gpl[0]', 'gpl[1]'
    elif route == 'handle':
        # (`var` only for the handle that is replaced: a field written
        # through a captured `var` handle is another matter)
        L.line(f'{"var" if change == "whole" else "val"} ms = shared {make(1)}')
        L.line(f'{"var" if change == "other" else "val"} mo = shared {make(2)}')
        place, twin = 'ms', 'mo'
    elif route == 'handlefield':
        g.tops.append(f'object PHold {{\n    var s: shared {T}\n    var o: shared {T}\n    init() {{\n'
                      f'        self.s = shared {make(1)}\n        self.o = shared {make(2)}\n    }}\n}}')
        params, call = 'a: shared PHold', 'pscene(ph)'
        b.line('val ph = shared PHold()')
        place, twin = 'a.s', 'a.o'
    elif route == 'pointer':
        g.tops.append(f'var gps: {T} = {make(1)}')
        g.tops.append(f'var gpo: {T} = {make(2)}')
        params, call = f'p: *{T}, q: *{T}', 'pscene(gps, gpo)'
        place, twin = 'p', 'q'
    elif route == 'heap':
        L.line(f'var ms = heap {make(1)}')
        L.line(f'var mo = heap {make(2)}')
        place, twin = 'ms', 'mo'
    else:
        g.tops.append(f'var gpf: [{T}; 2] = [{make(1)}, {make(2)}]')
        place, twin = 'gpf[0]', 'gpf[1]'
    target = twin if change == 'other' else place
    if route == 'pointer':
        # the change names the global the pointer leads to
        target = {'p': 'gps', 'q': 'gpo'}[target]
    X = 'a' if via == 'varparam' else target
    if route in ('handle', 'handlefield'):
        whole = lambda X: f'{X} = shared PBag(50)'
    stmt = {'buffer': lambda: grow(X), 'whole': lambda: whole(X), 'other': lambda: whole(X),
            'counted': lambda: counted(X), 'within': lambda: within(X),
            'number': lambda: f'{X}.count = {X}.count + 1',
            'box': lambda: f'{X}.cell = Box[Int](5)',
            'reads': lambda: f'pseen = pseen + {X}.first()' if behind
                             else f'pseen = pseen + pread({X}, 0)'}[change]()
    stops = change in ('buffer', 'whole', 'box', 'within')
    if route in ('handle', 'handlefield') and change == 'whole':
        stops = False       # the handle is replaced, the object is kept
    if boxed:
        g.tag('boxed')
    if behind:
        g.tag('behind')
    g.tag(kind, site, via, route, change, rounds, 'breaks' if stops else 'runs')
    mf = None
    if via == 'varparam':
        g.tops.append(f'func pchg(var a: {T}) -> Int {{\n    ' + stmt.replace('\n', '\n    ') + '\n    return 0\n}')
        later = f'pchg({target})'
    else:
        # written at the call: a closure kept in a `val` may not capture
        # a value that owns a list (E0328)
        mf = 'func() {\n' + '\n'.join('    ' + x for x in stmt.split('\n')) + '\n}'
        later = f'pcall({mf})'
    use = {'arg': f'pread({place}, {later})', 'recv': f'{place}.first_plus({later})',
           'given': f'pafter({place}, {mf})', 'recvgiven': f'{place}.first_after({mf})'}[site]
    L.line('var mwant = 1001')
    if rounds == 'loop':
        L.line('var mi = 0')
        L.open('while mi < 3')
        L.line(f'pbeat({use}, mwant)')
        if change == 'counted':
            L.line('mwant = 1050')
        if change == 'number':
            L.line('mwant = mwant + 7')
        if change == 'whole' and not stops:
            L.line('mwant = 50050')     # the object the new handle names
        L.line('mi += 1')
        L.close()
    else:
        L.line(f'pbeat({use}, mwant)')
    if route == 'heap':
        L.line('free ms')
        L.line('free mo')
    L.line('return 0')
    body = '\n'.join(L.lines)
    g.tops.append(f'func pscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'pbeat({call}, 0)')
    b.line('println("done")')
    g.safe = not stops
    g.must = False
    g.expect = 'stop' if stops else 'kept'
    return b


def area_ifaceelem(g):
    """An element of a list of interface values lent by value to an
    operation while code the operation runs replaces the element (#2033).
    Such a list keeps a column for each implementor and an order of
    entries that say where each element is: the element has no one
    address and is released in its column. The generated code holds the
    element by its entry in the order, parks what an assignment of the
    element would release, and pins the list for as long as the hold
    lasts, by the pin under which it may grow (#2310).

    `size` is the implementor that is lent: `small`, kept in the interface
    value, or `large`, which the list lends through a pointer into its
    column (the operation is given a copy the caller keeps). `route` is
    the list: a global, a list behind a handle (`field`), a list in an
    element of a global list (`nested`). `read` is how the element is
    named: `xs[i]` (`index`), at an index a call computes (`computed`),
    `xs.get(i)` (`get`), `xs.get_unchecked(i)` (`unchecked`), the variable
    of a loop over the list (`forvar`).
    `site` is the operation: an argument of a function that runs a
    function value and reads its parameter (`arg`), the same reading
    through a type match (`match`), an optional parameter (`opt`), an
    argument before a later one that runs the change (`later`), a
    function that assigns the element itself (`callee`, a global list
    only), a method of the interface called on the element, which makes
    the change and then reads `self` (`method`, a global list only). `wrap`
    puts the operation in an interpolation, after another call on the
    list (`interp`). `op` is the change. The run goes to its end and the callee read
    what it was lent: another implementor (`dot`), the same one
    (`refill`), the element and the last of its column, more than once
    (`twice`), `reverse()` and the element where it then lies (`reverse`),
    a push within the capacity and the element (`pushfit`). The list may
    grow and other elements may be inserted and removed while the element
    is lent (#2310), and the hold goes with the entry: growing past the
    capacity (`grow`), an insert before the element (`insert`), and each
    followed by an assignment of the element where it then lies, which
    parks what the callee reads (`growset`, `insertset`, and after the
    remove of another element, `removeother`, or a pop, `popother`). The
    run stops: `clear`, a new list in the place (`renew`), the `remove` of
    the element that is lent; and under the variable of a loop, which
    pins the list for the loop, every change that moves an entry. `how`:
    once (`direct`) or in a loop of three rounds, each reading what the
    round before left (`loop`).

    The route `unordered` is a global `[IShow, unordered]`, whose loop reads
    one implementor after another and which has no element to assign: every
    element is lent from the variable of the loop, and the change is one
    push within the capacity (`pushonce`, the run goes to its end) or
    `clear`, `grow`, `renew` (the run stops at the pin).

    Every program checks what the callee read against what the element
    held when it was lent, and the test runs it under valgrind
    (PF_BORROW_MEMCHECK): a read of freed memory, a leak of the parked
    value, a wrong value, a run past a list that moved and a stop where
    nothing moved all fail. Near miss (`g.safe`): another element is
    replaced (`other`)."""
    g.family = 'ifaceelem'
    KEPT = ('dot', 'refill', 'twice', 'reverse', 'pushfit')
    STOPS = ('clear', 'remove', 'insert', 'grow', 'renew')
    MOVES = ('growset', 'insertset', 'removeother', 'popother')
    size = g.pick('small', 'large')
    route = g.pick('global', 'global', 'field', 'nested')
    read = g.pick('index', 'index', 'computed', 'get', 'unchecked', 'forvar')
    site = g.pick('arg', 'arg', 'match', 'opt', 'later', 'callee')
    op = g.pick(*(KEPT + KEPT + STOPS))
    how = g.pick('direct', 'direct', 'loop')
    near = g.pick(None, None, None, 'other')
    idx = g.pick(0, 2)
    # (drawn after the choices above, which stay what they were)
    wrap = g.pick('plain', 'plain', 'interp')
    extra = g.pick(None, None, None, 'method', 'unordered', 'unordered')
    if extra == 'method':
        site = 'method'
    if site in ('callee', 'method'):
        route = 'global'
    unordered = extra == 'unordered'
    if unordered:
        route, read, how, near = 'unordered', 'forvar', 'direct', None
        site = 'arg' if site == 'callee' else site
        op = g.pick('pushonce', 'pushonce', 'clear', 'grow', 'renew')
    # (drawn after everything above, #2310: the list changes under the hold
    # and the element is assigned afterwards)
    more = g.pick(None, None, None, 'growset', 'insertset', 'removeother', 'popother')
    if more and not unordered:
        op = more
    if op in STOPS or op in MOVES:
        near, how = None, 'direct'
    # The list may grow and other elements may be inserted and removed
    # while the element is lent (#2310). A loop over the list pins it for
    # its own sake: under the variable of a loop every one of these stops.
    stops = op in ('clear', 'renew', 'remove') or \
        (read == 'forvar' and op in ('grow', 'insert') + MOVES)
    if near == 'other' and op not in ('dot', 'refill'):
        op = 'dot'

    pad = ''.join(f'    val p{k}: Int\n' for k in range(12)) if size == 'large' else ''
    padv = '0, ' * 12 if size == 'large' else ''
    full = lambda k: f'ILab({padv}{k}, [{k}, 2, 3])'
    poke = site == 'method'
    g.tops.append('interface IShow {\n    readonly func first() -> Int\n'
                  + ('    readonly func poke() -> Int\n' if poke else '') + '}')
    g.tops.append('object ILab impl IShow {\n' + pad + '    val n: Int\n    val parts: [Int]\n'
                  '    readonly func first() -> Int { return self.parts[0] }\n'
                  + ('    readonly func poke() -> Int {\n        ielem()\n        return self.parts[0]\n    }\n'
                     if poke else '') + '}')
    g.tops.append('object IDot impl IShow {\n    val n: Int\n'
                  '    readonly func first() -> Int { return self.n }\n'
                  + ('    readonly func poke() -> Int {\n        ielem()\n        return self.n\n    }\n'
                     if poke else '') + '}')
    g.tops.append('func ibeats(s: String, want: String) {\n    if s != want {\n        println("{inone[5]}")\n    }\n}')
    g.tops.append('var inone: [Int] = []')
    g.tops.append('func ibeat(n: Int, want: Int) {\n    if n != want {\n        println("{inone[5]}")\n    }\n}')
    g.tops.append('func irun(f: func() -> Void) {\n    f()\n}')
    g.tops.append('func icall(f: func() -> Void) -> Int {\n    f()\n    return 0\n}')
    g.tops.append('func ione() -> Int {\n    return 1\n}')
    if site == 'match':
        g.tops.append('func iread(a: IShow, f: func() -> Void) -> Int {\n    match a {\n'
                      '        ILab(l) -> {\n            irun(f)\n            return l.parts[0]\n        }\n'
                      '        IDot(d) -> {\n            irun(f)\n            return d.n\n        }\n    }\n'
                      '    return 0\n}')
    else:
        g.tops.append('func iread(a: IShow, f: func() -> Void) -> Int {\n    irun(f)\n    return a.first()\n}')
    g.tops.append('func iread_opt(a: IShow?, f: func() -> Void) -> Int {\n    if a != null {\n'
                  '        return iread(a, f)\n    }\n    irun(f)\n    return -1\n}')
    g.tops.append('func ipair(a: IShow, n: Int) -> Int {\n    return a.first() + n\n}')
    g.tops.append('object IShelf {\n    var items: [IShow]\n    init() {\n        self.items = []\n    }\n}')

    b = Body()
    L = Body(1)
    params, call = '', 'iscene()'
    if route == 'unordered':
        g.tops.append('var gxs: [IShow, unordered] = []')
        g.tops.append('var igate = 0')
        xs, own = 'gxs', 'gxs'
    elif route == 'global':
        g.tops.append('var gxs: [IShow] = []')
        xs, own = 'gxs', 'gxs'
    elif route == 'field':
        params, call = 'a: shared IShelf', 'iscene(ih)'
        b.line('val ih = shared IShelf()')
        xs, own = 'a.items', 'ih.items'
    else:
        g.tops.append('var grows: [IShelf] = []')
        b.line('grows.push(IShelf())')
        b.line('grows.push(IShelf())')
        xs, own = 'grows[1].items', 'grows[1].items'
    for v in (full(1), 'IDot(9)', full(2), full(3)):
        b.line(f'{own}.push({v})')

    t = 3 if near == 'other' else idx
    fresh = 'IDot(50)' if op in ('dot', 'reverse', 'pushfit') else full(50)
    if op in ('dot', 'refill'):
        change = [f'{xs}[{t}] = {fresh}']
    elif op == 'twice':
        change = [f'{xs}[{idx}] = IDot(60)', f'{xs}[3] = IDot(61)', f'{xs}[{idx}] = {full(62)}',
                  f'{xs}[3] = {full(3)}', f'{xs}[{idx}] = {fresh}']
    elif op == 'reverse':
        # the list has four elements here: a `pushfit` never comes with it
        change = [f'{xs}.reverse()', f'{xs}[{3 - idx}] = {fresh}', f'{xs}.reverse()']
    elif op == 'pushonce':
        change = [f'if igate == 0 {{\n    igate = 1\n    {xs}.push(IDot(70))\n}}']
    elif op == 'pushfit':
        change = [f'{xs}.push(IDot(70))', f'{xs}[{idx}] = {fresh}']
    elif op == 'clear':
        change = [f'{xs}.clear()']
    elif op == 'remove':
        change = [f'val gone = {xs}.remove({idx})']
    elif op == 'insert':
        change = [f'{xs}.insert(0, IDot(71))']
    elif op == 'grow':
        change = [f'for gi in range(200) {{\n    {xs}.push(IDot(gi))\n}}']
    elif op == 'growset':
        change = [f'for gi in range(200) {{\n    {xs}.push(IDot(gi))\n}}', f'{xs}[{idx}] = IDot(50)']
    elif op == 'insertset':
        change = [f'{xs}.insert(0, IDot(71))', f'{xs}.insert({idx + 2}, {full(72)})',
                  f'{xs}[{idx + 1}] = IDot(50)']
    elif op == 'removeother':
        # the element at 1 is never the one that is lent (0 or 2)
        change = [f'val gone = {xs}.remove(1)', f'{xs}[{idx - 1 if idx > 1 else idx}] = IDot(50)']
    elif op == 'popother':
        change = [f'val gone = {xs}.pop()', f'{xs}[{idx}] = IDot(50)']
    else:
        change = [f'{xs} = []']
    # what the list holds afterwards: (position, first())
    lent = idx + 1 if idx == 0 else 2
    if op == 'grow':
        after = [(idx, lent), (3, 3), (1, 9), (203, 199)]
    elif op == 'insert':
        after = [(0, 71), (idx + 1, lent), (4, 3), (2, 9)]
    elif op == 'growset':
        after = [(idx, 50), (3, 3), (1, 9), (203, 199)]
    elif op == 'insertset':
        after = [(0, 71), (idx + 1, 50), (idx + 2, 72), (5, 3)]
    elif op == 'removeother':
        after = [(idx - 1 if idx > 1 else idx, 50), (2, 3)]
    elif op == 'popother':
        after = [(idx, 50), (1, 9)]
    else:
        after = None
    lines = '\n'.join('    ' + ln for c in change for ln in c.split('\n'))
    if site == 'callee':
        g.tops.append(f'func iself(a: IShow) -> Int {{\n{lines}\n    return a.first()\n}}')
        fv = None
    elif route == 'field':
        L.line('val mf = func() {\n' + lines + '\n}')
        fv = 'mf'
    else:
        g.tops.append(f'func ielem() {{\n{lines}\n}}')
        fv = 'ielem'
    g.tag(size, route, read, site, op, how, wrap, near or 'breaks')

    place = {'index': f'{xs}[{idx}]', 'computed': f'{xs}[ione() + {idx - 1}]',
             'get': f'{xs}.get({idx})', 'unchecked': f'{xs}.get_unchecked({idx})',
             'forvar': 'ms'}[read]
    if site == 'callee':
        use = f'iself({place})'
    elif site == 'method':
        use = f'{place}.poke()'
    elif site == 'later':
        use = f'ipair({place}, icall({fv}))'
    elif site == 'opt':
        use = f'iread_opt({place}, {fv})'
    else:
        use = f'iread({place}, {fv})'
    L.line(f'var mwant = {idx + 1 if idx == 0 else 2}')
    def beat(v, want):
        if wrap == 'interp':
            # the element before it is read by a call of the same line
            L.line(f'ibeats("{{ione()}}:{{{v}}}", "1:{{{want}}}")')
        else:
            L.line(f'ibeat({v}, {want})')
    def once():
        if unordered:
            # every element is lent; each call reads the one it was given
            L.line('var mt = 0')
            L.open(f'for ms in {xs}')
            L.line(f'mt += {use}')
            L.close()
            beat('mt', 15)
        elif read == 'forvar':
            L.line('var mk = 0')
            L.open(f'for ms in {xs}')
            L.open(f'if mk == {idx}')
            beat(use, 'mwant')
            L.close()
            L.line('mk += 1')
            L.close()
        else:
            beat(use, 'mwant')
    if how == 'loop':
        L.line('var mi = 0')
        L.open('while mi < 3')
        once()
        if near != 'other':
            L.line('mwant = 50')
        L.line('mi += 1')
        L.close()
    else:
        once()
    if not stops and not unordered and after is not None:
        for at, want in after:
            L.line(f'ibeat({xs}[{at}].first(), {want})')
    elif not stops and not unordered:
        # what the list holds afterwards
        L.line(f'ibeat({xs}[{idx}].first(), {"mwant" if near == "other" else 50})')
        L.line(f'ibeat({xs}[3].first(), {50 if near == "other" else 3})')
        L.line(f'ibeat({xs}[1].first(), 9)')
    L.line('return 0')
    body = '\n'.join(L.lines)
    g.tops.append(f'func iscene({params}) -> Int {{\n{body}\n}}')
    b.line(f'ibeat({call}, 0)')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'stop' if stops else 'kept'
    return b


# What stands between the check and the read in area_paramcheck: the name
# of the class, the lines before the check, the lines of the place, and how
# it is used. `stmt`: the read follows it. `inner`: the read stands inside
# it, at READ. `self`: it is the read (E0377). `cond`: it is an operand of
# the condition. `block` marks a place whose hidden code is a `copy`, `drop`
# or `to_string` block (a near miss that runs keeps it harmless, so that
# what runs when is not this area's subject); `norun` a place only rejected
# programs hold (a thread).
PC_ENDERS = {
    'call': ([], ['khid()'], 'stmt', ''),
    'callexpr': ([], ['kbeat(khidn(), 1)'], 'stmt', ''),
    'direct': ([], ['DIRECT'], 'stmt', ''),
    'method': (['var km = KM()'], ['km.go()'], 'stmt', ''),
    'construct': ([], ['val kmade = KI()'], 'stmt', ''),
    'heap': ([], ['val kboxed = heap KI()'], 'stmt', 'norun'),
    'sharedval': ([], ['val kshd = shared KI()'], 'stmt', ''),
    'listobj': (['val kt = KT(1)'], ['val kts = [kt]'], 'stmt', 'block'),
    'listint': ([], ['val kns = [1, 2, 3]'], 'stmt', ''),
    'slice': (['val knums = [1, 2, 3]'], ['val kpart = knums[0..2]'], 'stmt', ''),
    'closureval': ([], ['val kg = func() { khid() }'], 'stmt', ''),
    'copyval': (['val kt = KT(1)'], ['val ku = kt'], 'stmt', 'block'),
    'copyvar': (['val kt = KT(1)'], ['var ku = kt'], 'stmt', 'block'),
    'dropassign': (['val kd = KD(1)', 'var kd2 = KD(2)'], ['kd2 = kd'], 'stmt', 'block'),
    'interp': (['val kshown = KS(1)'], ['val ktext = "{kshown}"'], 'stmt', 'block'),
    'interpsame': (['val kshown = KS(1)'], ['val ktext = "{kshown} {READN}"'], 'inner', 'block'),
    'equals': (['val kea = KN.A(1)', 'val keb = KN.B'], ['val ksame = kea == keb'], 'stmt', ''),
    'mapget': (['var kmap = Map[String, Int]()', 'kmap.put("a", 1)'],
               ['val kone = kmap.get_or("a", 0)'], 'stmt', ''),
    'matchcopy': (['val ke = KE.A(KT(1))', 'var kz = 0'],
                  ['match ke {', '    KE.A(u) -> { kz = u.k }', '    else -> { kz = 1 }', '}'],
                  'stmt', 'block'),
    'valuematch': (['val ke = KE.A(KT(1))'],
                   ['val kz2 = match ke {', '    KE.A(u) -> u.k', '    else -> 0', '}'],
                   'stmt', 'block'),
    'enumcons': (['val kt = KT(1)'], ['val ke2 = KE.A(kt)'], 'stmt', 'block'),
    'free': (['val kfb = heap KD(1)'], ['free kfb'], 'stmt', 'block'),
    'innerdefer': (['var kc = true'], ['if kc {', '    defer { DIRECT }', '}'], 'stmt', ''),
    'loopwhile': (['var ki = 0'], ['while ki < 2 {', '    READ', '    DIRECT', '    ki += 1', '}'],
                  'inner', ''),
    'loopbare': (['var ki = 0'], ['while ki < 2 {', '    READ', '    ki += 1', '}'], 'inner', ''),
    'loopfor': (['val knums = [1, 2]'], ['for kx in knums {', '    READ', '    DIRECT', '}'],
                'inner', ''),
    'loopafter': (['var ki = 0'], ['while ki < 2 {', '    DIRECT', '    ki += 1', '}'], 'stmt', ''),
    'paramwrite': ([], ['kn = 5'], 'stmt', ''),
    'spawn': ([], ['spawn("kjob") { khid() }'], 'stmt', 'norun'),
    'await': (['val kjob = spawn("kjob") { return khidn() }'], ['val kgot = await kjob'],
              'stmt', 'norun'),
    'ifcond': ([], ['if kcleared() {', '    kcount += 1', '}'], 'stmt', ''),
    'ifcondread': ([], ['if kcleared() {', '    READ', '}'], 'inner', ''),
    'elseonly': ([], ['if kl > 100 {', '    kl = 0', '} else {', '    DIRECT', '}'], 'stmt', ''),
    'matcharm': ([], ['match kcol {', '    KC.Red -> { DIRECT }', '    else -> { kl = 0 }', '}'],
                 'stmt', ''),
    'exprorder': ([], ['ksum += khidn() + READN'], 'inner', ''),
    'argorder': ([], ['kbeat(khidn(), READN)'], 'inner', ''),
    'indexorder': (['val knums = [1, 2, 3]'], ['ksum += knums[khidn()] + READN'], 'inner', ''),
    'interporder': ([], ['println("{khidn()} {READN}")'], 'inner', ''),
    'retexpr': ([], ['return khidn() + READN'], 'inner', ''),
    'deferread': ([], ['defer { ksum += READN }'], 'inner', ''),
    'loopcond': (['var ki = 0'], ['while ki < READN {', '    DIRECT', '    ki += 1', '}'],
                 'inner', ''),
    'operand': ([], ['PL.rename(kfresh())'], 'self', ''),
    'operandarg': ([], ['kshow(PL.name, kfresh())'], 'self', ''),
    'opconcat': ([], ['val kcat = PL.name + kfresh()'], 'self', ''),
    'opinterp': ([], ['val kcat = "{PL.name} {kfresh()}"'], 'self', ''),
    'opequal': ([], ['val ksame2 = PL.name == kfresh()'], 'self', ''),
    'oplist': ([], ['val kboth = [PL.name, kfresh()]'], 'self', ''),
    'opassign': ([], ['PL.n += khidn()'], 'self', ''),
    'opwhole': ([], ['kbeat(ktwo(PL, khidn()), 4)'], 'self', ''),
    'andcall': ([], [], 'cond', ''),
    'and3call': ([], [], 'cond', ''),
    'elifcall': ([], [], 'cond', ''),
    'orcall': ([], [], 'cond', ''),
}
PC_NAME = 'name number 3, long enough for the heap'


def area_undermethod(g):
    """A `for` loop over a list of interface values that starts inside a
    method which is running on an element of that list (#2473).

    `uwalk` runs on the element `r` of the list and changes its receiver in
    every round of a loop over the list. `layout` is the implementor of
    that element: one that lies in the interface value (`small`), one kept
    in its column (`large`), or the only implementor of the interface,
    which lies in the interface value whatever its size (`single_small`,
    `single_large`). `part` is what the method changes besides a number: a
    String it replaces (`string`), a list it grows (`grow`) or replaces
    (`renew`), nothing (`number`). `where` is the function that has the
    loop: the method (`method`), another method of the receiver (`other`),
    a function with a `var` parameter the method hands `self` to
    (`helper`). `reach` is how the method is called: on the element by its
    position (`position`), in a function that is given the position
    (`callee`), on a `var` parameter of interface type that was given the
    element (`varparam`). `place` is the list: a global, or a field of a
    global object (`field`). `use` is how the round reads its variable
    after the change: a readonly method (`method`), a function it is lent
    to (`lent`), the arm of a type match (`match`); `twice` reads it
    before the change as well.

    The variable of the round of the receiver is the receiver, whatever
    the layout: every read is compared with the element read by its
    position, and the test runs the program under valgrind
    (PF_BORROW_MEMCHECK), so a stale number, a read of what the method
    released and a leak all fail. The call that runs the method is E0377
    with the checker on (a call through an interface has the clashes of
    the methods that implement it): a break every function of which is
    verified fails. Near misses (`g.safe`), which are exact and are
    accepted in every mode: the receiver is an element of another list
    of the same interface (`distinct`), the change comes after the loop
    (`after`), the loop changes nothing (`quiet`), and a change of a
    number alone (`number`), which releases nothing and still has to be
    read where it lies."""
    g.family = 'undermethod'
    layout = g.pick('small', 'small', 'large', 'single_small', 'single_large')
    part = g.pick('string', 'string', 'grow', 'renew', 'number')
    where = g.pick('method', 'method', 'other', 'helper')
    reach = g.pick('position', 'position', 'callee', 'varparam')
    place = g.pick('global', 'global', 'field')
    use = g.pick('method', 'method', 'lent', 'match')
    twice = g.chance(0.3)
    near = g.pick(None, None, None, 'distinct', 'after', 'quiet')
    r = g.pick(0, 1, 2)
    g.tag(layout, part, where, reach, place, use, 'twice' if twice else 'once', f'r{r}',
          near or 'breaks')

    single = layout.startswith('single')
    mine = 'ULarge' if layout.endswith('large') else 'USmall'
    types = [mine] if single else ['USmall', 'ULarge']
    pad = ['a', 'b', 'c', 'd', 'e', 'f', 'h', 'i', 'j', 'k', 'l', 'm']
    xs = 'uw.items' if place == 'field' else 'uxs'

    owned = {'string': 'var tag: String', 'grow': 'var pts: [Int]', 'renew': 'var pts: [Int]',
             'number': None}[part]
    made = {'string': 'self.tag = uname(n)', 'grow': 'self.pts = [n, n, n]',
            'renew': 'self.pts = [n, n, n]', 'number': None}[part]
    size = {'string': '{0}.tag.len()', 'grow': '{0}.pts.len()', 'renew': '{0}.pts.len()',
            'number': '7'}[part]

    def change(t):
        out = [f'{t}.n += 10']
        if part == 'string':
            out.append(f'{t}.tag = uname({t}.n * 97)')
        elif part == 'grow':
            out.append(f'for q in range(40) {{\n    {t}.pts.push(q)\n}}')
        elif part == 'renew':
            out.append(f'{t}.pts = [{t}.n, {t}.n, {t}.n, {t}.n, {t}.n]')
        return out

    reads = [0]

    def read(i):
        reads[0] += 1
        got = {'lent': 'usum(x)', 'match': f'um{reads[0]}'}.get(use, 'x.sum()')
        out = []
        if use == 'match':
            out.append(f'var {got} = 0')
            arms = '\n'.join(f'    {t}(q) -> {{\n        {got} = q.n * 1000 + {size.format("q")}\n    }}'
                             for t in types)
            out.append('match x {\n' + arms + '\n}')
        out.append(f'ubeat({got}, {xs}[{i}].sum())')
        return out

    def loop(t):
        out = ['var ui = 0', f'for x in {xs} {{']
        body = []
        if twice:
            body += read('ui')
        if near not in ('after', 'quiet'):
            body += change(t)
        body += read('ui')
        body.append('ui += 1')
        out += ['    ' + y for x in body for y in x.split('\n')]
        out.append('}')
        if near == 'after':
            out += change(t)
        return out

    g.tops.append('func uname(i: Int) -> String {\n'
                  '    return "name number {i} that is long enough for the heap"\n}')
    g.tops.append('var unone: [Int] = []')
    g.tops.append('func ubeat(n: Int, want: Int) {\n    if n != want {\n        println("{unone[5]}")\n    }\n}')
    g.tops.append('interface UShape {\n    readonly func sum() -> Int\n    func uwalk()\n}')
    for t in types:
        fields = ['var n: Int'] + ([owned] if owned else [])
        inits = ['self.n = n'] + ([made] if made else [])
        if t == 'ULarge':
            fields += [f'var {x}: Int' for x in pad]
            inits += [f'self.{x} = n' for x in pad]
        if where == 'method':
            walk, extra = loop('self'), ''
        elif where == 'other':
            walk = ['self.uinner()']
            extra = '    func uinner() {\n' + '\n'.join('        ' + x for y in loop('self')
                                                          for x in y.split('\n')) + '\n    }\n'
        else:
            walk = [f'uhelp_{t}(self)']
            extra = ''
            g.tops.append(f'func uhelp_{t}(var o: {t}) {{\n' +
                          '\n'.join('    ' + x for y in loop('o') for x in y.split('\n')) + '\n}')
        g.tops.append(
            f'object {t} impl UShape {{\n' + ''.join(f'    {x}\n' for x in fields) +
            '    init(n: Int) {\n' + ''.join(f'        {x}\n' for x in inits) + '    }\n' +
            f'    readonly func sum() -> Int {{\n        return self.n * 1000 + {size.format("self")}\n    }}\n' +
            '    func uwalk() {\n' + '\n'.join('        ' + x for y in walk for x in y.split('\n')) +
            '\n    }\n' + extra + '}')
    g.tops.append('func usum(s: UShape) -> Int {\n    return s.sum()\n}')
    elems = [f'{mine if i == r else types[(i + 1) % len(types)]}({i + 1})' for i in range(3)]
    if place == 'field':
        g.tops.append('object UWorld {\n    var items: [UShape]\n    init() {\n'
                      f'        self.items = [{", ".join(elems)}]\n    }}\n}}')
        g.tops.append('var uw: UWorld = UWorld()')
    else:
        g.tops.append(f'var uxs: [UShape] = [{", ".join(elems)}]')
    # the receiver of a near miss that is another list's element
    g.tops.append(f'var uys: [UShape] = [{mine}(8), {mine}(9)]')
    target = 'uys' if near == 'distinct' else xs
    at = r if near != 'distinct' else r % 2
    b = Body()
    if reach == 'position':
        b.line(f'{target}[{at}].uwalk()')
    elif reach == 'callee':
        g.tops.append(f'func ugo(i: Int) {{\n    {target}[i].uwalk()\n}}')
        b.line(f'ugo({at})')
    else:
        g.tops.append('func urelay(var s: UShape) {\n    s.uwalk()\n}')
        b.line(f'urelay({target}[{at}])')
    b.line(f'var utotal = 0')
    b.open(f'for x in {xs}')
    b.line('utotal += x.sum()')
    b.close()
    b.line('println("{utotal} {uys[0].sum()}")')
    # A number written into the element releases nothing: the rule does not
    # hold it (as for a list of objects), every mode accepts the program,
    # and the round still reads the number where it lies.
    g.safe = near is not None or part == 'number'
    g.must = False
    return b


def area_paramcheck(g):
    """A null check of a `var` parameter, or of a field path through a
    `shared` handle, and a read of the place as what the check found
    (#2219, #2080). The parameter is the caller's variable and the field is
    behind a handle others hold: the check holds only up to the next place
    where code runs that the function cannot see into, or the next write to
    anything but a local `var` of the function (src/analyzer/unseen_code.h
    is the list of those places).

    `place` is what is checked: a `var` parameter (`param`) or the path
    `o.h.slot` (`field`). `reach` is how other code reaches it: the
    caller's variable is a global a helper assigns (`global`), a local a
    closure of the caller captures and hands in (`closure`), a local given
    to two `var` parameters (`twice`), a field of a shared object whose
    handle is given too (`handle`); the field path's object is reached
    through a global copy of the handle (`ghandle`) or a second handle
    given to the function (`handle2`). `check` is the form of the check:
    `if p != null` (`if`), an early return (`ret`), `while p != null` of
    one round (`while`), `p != null and ...` (`and`), the `else` of
    `if p == null` (`else`), `not (p == null)` (`not`), an `else` that
    returns (`elseret`). The hidden code assigns null to the place
    (`nulls`) or adds to a counter (`harmless`); where the route cannot
    carry the write into a block (a closure, a second parameter) the block
    is harmless.

    The class of what stands between the check and the read is a key of
    PC_ENDERS: a call, a call in an expression, a write through the other
    name, a method call, a construction, `heap`, `shared`, a list literal
    of objects or of numbers, a slice, a closure value, a `val` or `var`
    of a value with a `copy` block, an assignment that replaces a value
    with a `drop` block, an object in a string (before the read or in the
    same string), `==` on an enum with payloads, a read of a map (a method
    call: a map has no subscript), a `match` statement and a value `match`
    that bind a payload with a `copy` block, an enum value, `free`, an
    inner block with a `defer`, a `while` or `for` loop begun after the
    check (the read in its body or after it), a write to another `var`
    parameter, `spawn`, `await`, the condition of an inner `if` (the read
    after it or under it), one branch of an inner `if` or `match`, an
    operand before the read in the same sum, call, subscript, string or
    `return`, a `defer` that holds the read, a loop whose condition holds
    the read (`loopcond`), a later operand of the operation the place is
    used in (E0377: a method of the place, a call, `+`, a string, `==`, a
    list literal, `+=`, the place itself as an argument), a later operand
    of the condition (`andcall`, `and3call`, `orcall`), the condition of
    an `elif` (`elifcall`). `where` puts the read or the place in an inner
    `if`.

    The oracle is exact in both directions. A program with such a place
    between check and read is rejected by `ironc check` with one E0204 (one
    E0377 for the operand shapes), and with --borrow-check=on and =strict
    as well, whether the hidden code assigns null or not: accepted is
    `missed`. Near misses (`g.safe`) are accepted in the three modes, run
    under valgrind (PF_BORROW_MEMCHECK) and print what the generator
    computed; a wrong number also stops the run at an index out of range:
    the read comes before the place (`before`), what is needed is read
    into a `val` first (`val`), the place is checked again after it
    (`recheck`), only code that ends nothing stands between: writes of
    number fields of the parameter, of locals, arithmetic, a `match` on a
    plain enum, tests against null (`nonender`), the place is the last
    statement of the block (`last`), a number read through the parameter
    is an operand before one that runs the hidden code (`numoperand`), the
    check is made in every round of a loop that reads and then runs the
    place (`eachround`).
    A rejected near miss is `over_reject`. The object has a `String`
    field, so a read of a null's payload is one valgrind sees.

    Not drawn: a write of a number field of the checked value, or of a
    sibling field, through the handle of a field path
    (`o.h.slot.n += 1`), which ends the check of the path today. The
    read in the condition of a loop begun after the check (`loopcond`) was
    accepted when this area was written, and is what it found."""
    g.family = 'paramcheck'
    place = g.pick('param', 'param', 'param', 'param', 'param', 'field', 'field')
    if place == 'param':
        reach = g.pick('global', 'global', 'closure', 'twice', 'handle')
    else:
        reach = g.pick('ghandle', 'handle2')
    check = g.pick('if', 'if', 'ret', 'while', 'and', 'else', 'not', 'elseret')
    nulls = g.pick(True, True, False)
    near = g.pick(None, None, None, None, None, None, None, None, None, None, None, None,
                  'before', 'val', 'recheck', 'nonender', 'last', 'numoperand', 'eachround')
    cls = g.pick(*PC_ENDERS)
    where = g.pick('flat', 'flat', 'readnested', 'endernested')
    pre, lines, kind, flag = PC_ENDERS[cls]
    if near is not None:
        # a near miss holds a place the read can come before, and runs
        # (a second round would free again)
        while kind != 'stmt' or flag == 'norun' or (near == 'eachround' and cls == 'free'):
            cls = g.pick(*PC_ENDERS)
            pre, lines, kind, flag = PC_ENDERS[cls]
        if flag == 'block':
            nulls = False
        where = 'flat'
        if near in ('nonender', 'numoperand'):
            cls, pre, lines = 'none', [], []
    if kind == 'cond':
        check = {'andcall': 'and', 'and3call': 'and3', 'elifcall': 'elif', 'orcall': 'or'}[cls]
    if near == 'eachround':
        check = g.pick('roundbreak', 'roundand')
    if kind != 'stmt':
        where = 'flat'
    PL = 'p' if place == 'param' else 'o.h.slot'
    # the hidden code: in a function or a block, and written in the scene
    far = nulls and reach not in ('closure', 'twice')
    if not far:
        hidden = 'kcount += 1'
    elif reach == 'global':
        hidden = 'kgp = null'
    else:
        hidden = 'val h = kgh\n    if h != null {\n        h.slot = null\n    }'
    direct = {'global': 'kgp = null', 'closure': 'kf()', 'twice': 'q = null',
              'handle': 'h.slot = null', 'handle2': 'h2.slot = null', 'ghandle': 'khid()'}[reach]
    if not nulls and reach != 'closure':
        direct = 'kcount += 1'
    # does the place, when it runs, assign null
    scene_code = cls in ('direct', 'innerdefer', 'loopwhile', 'loopfor', 'loopafter', 'elseonly',
                         'matcharm', 'loopcond')
    silent = cls in ('listint', 'slice', 'closureval', 'equals', 'mapget', 'paramwrite', 'none')
    kills = nulls and not silent and (scene_code or far)

    top(g, 'object KP {\n    var n: Int\n    var name: String\n    init(n: Int) {\n        self.n = n\n'
           '        self.name = "name number {n}, long enough for the heap"\n    }\n'
           '    func rename(s: String) {\n        self.name = s\n    }\n}')
    top(g, 'object KH {\n    var slot: KP?\n    var m: Int\n    init() {\n        self.slot = KP(3)\n'
           '        self.m = 0\n    }\n}')
    top(g, 'object KO {\n    val h: shared KH\n}')
    top(g, 'var knone: [Int] = []')
    top(g, 'func kbeat(n: Int, want: Int) {\n    if n != want {\n        println("{knone[5]}")\n    }\n}')
    top(g, 'var kgp: KP? = null')
    top(g, 'var kgh: shared KH? = null')
    top(g, 'var kcount = 0')
    top(g, f'func khid() {{\n    {hidden}\n}}')
    top(g, 'func khidn() -> Int {\n    khid()\n    return 1\n}')
    top(g, 'func kcleared() -> Bool {\n    khid()\n    return true\n}')
    top(g, 'func kfresh() -> String {\n    khid()\n    return "fresh name, long enough for the heap"\n}')
    top(g, 'func kshow(a: String, b: String) {\n    kbeat(a.len() + b.len(), 75)\n}')
    top(g, 'func ktwo(a: KP, b: Int) -> Int {\n    return a.n + b\n}')
    top(g, 'object KM {\n    var k: Int\n    init() {\n        self.k = 0\n    }\n'
           '    func go() {\n        self.k = khidn()\n    }\n}')
    top(g, 'object KI {\n    var k: Int\n    init() {\n        self.k = khidn()\n    }\n}')
    top(g, 'object KT {\n    var k: Int\n    init(k: Int) {\n        self.k = k\n    }\n'
           '    copy {\n        khid()\n    }\n}')
    top(g, 'object KD {\n    var k: Int\n    init(k: Int) {\n        self.k = k\n    }\n'
           '    drop {\n        khid()\n    }\n}')
    top(g, 'object KS {\n    var k: Int\n    init(k: Int) {\n        self.k = k\n    }\n'
           '    readonly func to_string() -> String {\n        return "KS{khidn()}"\n    }\n}')
    top(g, 'enum KE {\n    A(KT),\n    B\n}')
    top(g, 'enum KN {\n    A(Int),\n    B\n}')
    top(g, 'enum KC {\n    Red,\n    Green\n}')

    # what the run computes: the number of the object, the sum, the local
    st = {'n': 3, 'sum': 0, 'kl': 1 if check == 'elseret' else 0, 'i': 0, 'out': []}

    def fresh(stem):
        st['i'] += 1
        return f'{stem}{st["i"]}'

    def read(final):
        """A read of the place as what the check found. One that calls ends
        the check itself, so it is drawn only as the last read."""
        kinds = ['sum', 'sum', 'name'] + (['write'] if place == 'param' else [])
        if final:
            kinds += ['beat', 'print', 'len', 'named']
        k = g.pick(*kinds)
        if k == 'sum':
            st['sum'] += st['n']
            return [f'ksum += {PL}.n']
        if k == 'name':
            return [f'val {fresh("krs")} = {PL}.name']
        if k == 'write':
            st['n'] += 1
            return [f'{PL}.n += 1']
        if k == 'beat':
            return [f'kbeat({PL}.n, {st["n"]})']
        if k == 'print':
            st['out'].append(f'n {st["n"]}')
            return [f'println("n {{{PL}.n}}")']
        if k == 'len':
            st['sum'] += len(PC_NAME)
            return [f'ksum += {PL}.name.len()']
        v = fresh('krs')
        st['sum'] += len(PC_NAME)
        return [f'val {v} = {PL}.name', f'ksum += {v}.len()']

    def quiet():
        """A statement that ends nothing."""
        kinds = ['local', 'copy', 'string', 'double', 'cap', 'alive', 'enum', 'localfield', 'test']
        if place == 'param':
            kinds += ['bump', 'set']
        k = g.pick(*kinds)
        if k == 'bump':
            st['n'] += 1
            return [f'{PL}.n += 1']
        if k == 'set':
            st['n'] += 2
            return [f'{PL}.n = {PL}.n + 2']
        if k == 'local':
            st['kl'] += 1
            return ['kl += 1']
        if k == 'copy':
            st['kl'] = st['n']
            return [f'kl = {PL}.n']
        if k == 'string':
            return [f'kstr = {PL}.name']
        if k == 'double':
            return [f'val {fresh("kq")} = {PL}.n * 2']
        if k == 'cap':
            return ['if kl > 100 {', '    kl = 0', '}']
        if k == 'alive':
            return [f'val {fresh("kalive")} = {PL} != null']
        if k == 'enum':
            st['kl'] += 1
            return ['match kcol {', '    KC.Red -> { kl += 1 }', '    else -> { kl += 2 }', '}']
        if k == 'localfield':
            return ['klo.n = 7']
        st['kl'] += 1
        return [f'if {PL}.n > 0 {{', '    kl += 1', '}']

    def fill(text):
        out = []
        for x in text:
            if 'READN' in x:
                out.append(x.replace('READN', f'{PL}.n'))
            elif x.strip() == 'READ':
                out += [x.replace('READ', r) for r in read(True)]
            else:
                out.append(x.replace('DIRECT', direct).replace('PL', PL))
        return out

    body = []
    if near is None:
        # (a read under a condition that ended the check is an error each)
        for _ in range(g.pick(0, 0, 1, 2) if kind != 'cond' else 0):
            body += quiet()
        if kind == 'cond':
            body += read(True)
        elif kind != 'stmt':
            body += fill(lines)
        else:
            e = fill(lines)
            if where == 'endernested':
                e = ['if kl >= 0 {'] + ['    ' + x for x in e] + ['}']
            body += e
            if g.chance(0.3):
                body.append('kl += 1')
            r = read(True)
            if where == 'readnested':
                r = ['if kl >= 0 {'] + ['    ' + x for x in r] + ['}']
            body += r
    elif near == 'before':
        if g.chance(0.5):
            body += read(False)
        body += read(True)
        body += fill(lines)
        st['kl'] += 1
        body.append('kl += 1')
    elif near == 'val':
        body.append(f'val kv = {PL}.n')
        body.append(f'val kvs = {PL}.name')
        body += fill(lines)
        st['sum'] += st['n'] + len(PC_NAME)
        body += ['ksum += kv', f'kbeat(kv, {st["n"]})', 'ksum += kvs.len()']
    elif near == 'recheck':
        if g.chance(0.5):
            body += read(False)
        body += fill(lines)
        keep = dict(st, out=list(st['out']))
        r = read(True)
        if kills:
            # the place is null now: what the read would have done is undone
            st.update(keep)
            st['sum'] += 100
        body += [f'if {PL} != null {{'] + ['    ' + x for x in r] + ['} else {', '    ksum += 100', '}']
    elif near == 'nonender':
        for _ in range(g.pick(1, 2, 3)):
            body += quiet()
            if g.chance(0.5):
                body += read(False)
        body += read(True)
    elif near == 'last':
        body += read(False)
        body += quiet()
        body += read(True)
        body += fill(lines)
    elif near == 'eachround':
        # the check is made in every round: the second finds what the
        # place of the first left
        st['sum'] += st['n'] * (1 if kills else 2)
        body += [f'ksum += {PL}.n'] + fill(lines) + ['kround += 1']
    else:
        if g.chance(0.5):
            body.append(f'kbeat({PL}.n, khidn() + {st["n"] - 1})')
        else:
            st['sum'] += len(PC_NAME) + 1
            body.append(f'ksum += {PL}.name.len() + khidn()')
        kills = far

    L = Body(1)
    L.line('var ksum = 0')
    for x in ('var kl = 0', 'var kstr = "a"', 'val kcol = KC.Red', 'var klo = KP(5)'):
        L.line(x)
    for x in pre:
        L.line(x)
    if check == 'if':
        L.open(f'if {PL} != null')
    elif check == 'not':
        L.open(f'if not ({PL} == null)')
    elif check == 'elseret':
        L.line(f'if {PL} != null {{\n    kl += 1\n}} else {{\n    return -1\n}}')
    elif check == 'or':
        L.line(f'if {PL} == null or kcleared() {{\n    return -1\n}}')
    elif check == 'and3':
        L.open(f'if {PL} != null and {PL}.n > 0 and kcleared()')
    elif check == 'roundbreak':
        L.line('var kround = 0')
        L.open('while kround < 2')
        L.line(f'if {PL} == null {{\n    break\n}}')
    elif check == 'roundand':
        L.line('var kround = 0')
        L.open(f'while {PL} != null and kround < 2')
    elif check == 'ret':
        L.line(f'if {PL} == null {{\n    return -1\n}}')
    elif check == 'while':
        L.open(f'while {PL} != null')
    elif check == 'and':
        if cls == 'andcall':
            L.open(f'if {PL} != null and kcleared()')
        else:
            L.open(f'if {PL} != null and ' + g.pick('ksum == 0', f'{PL}.n > 0'))
    elif check == 'else':
        L.line(f'if {PL} == null {{\n    ksum = -1')
        L.line('} else {')
        L.depth += 1
    else:
        L.line(f'if {PL} == null {{\n    ksum = -1')
        L.line('} elif kcleared() {\n    ksum = -2')
        L.line('} else {')
        L.depth += 1
    for x in body:
        L.line(x)
    if check == 'while':
        L.line('break')
    if check not in ('ret', 'elseret', 'or'):
        L.close()
    L.line('return ksum + kl')

    params = {'global': 'var p: KP?', 'closure': 'var p: KP?, kf: func() -> Void',
              'twice': 'var p: KP?, var q: KP?', 'handle': 'var p: KP?, h: shared KH',
              'ghandle': 'o: KO', 'handle2': 'o: KO, h2: shared KH'}[reach]
    b = Body()
    gone = 'kh.slot'
    if reach == 'global':
        b.line('kgp = KP(3)')
        args, gone = 'kgp', 'kgp'
    elif reach == 'closure':
        b.line('var kv: KP? = KP(3)')
        args, gone = 'kv, func() { ' + ('kv = null' if nulls else 'kcount += 1') + ' }', 'kv'
    elif reach == 'twice':
        b.line('var kv: KP? = KP(3)')
        args, gone = 'kv, kv', 'kv'
    else:
        b.line('val kh = shared KH()')
        b.line('kgh = kh')
        args = {'handle': 'kh.slot, kh', 'ghandle': 'KO(kh)', 'handle2': 'KO(kh), kh'}[reach]
    if cls == 'paramwrite':
        params += ', var kn: Int'
        b.line('var kwritten = 1')
        args += ', kwritten'
    g.tops.append(f'func kscene({params}) -> Int {{\n' + '\n'.join(L.lines) + '\n}')
    total = st['sum'] + st['kl']
    b.line(f'val kr = kscene({args})')
    b.line('println("sum {kr}")')
    b.line(f'println("gone {{{gone} == null}}")')
    b.line(f'kbeat(kr, {total})')
    b.line('kgp = null')
    b.line('kgh = null')
    g.want_out = '\n'.join(st['out'] + [f'sum {total}', f'gone {"true" if kills else "false"}',
                                        'end']) + '\n'
    g.tag(place, reach, check, 'nulls' if nulls and (far or scene_code) else 'harmless', cls,
          near or 'breaks', where)
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'E0377' if kind == 'self' else 'E0204'
    return b


def paramcheck_modes(g, ironc, d, name, res):
    """What area_paramcheck's oracle needs beyond pf_borrow.classify: the
    codes of `ironc check` in the three modes, and for a near miss that ran
    clean, what it printed against what the generator computed."""
    import os
    import re
    import pf_borrow
    d = os.path.abspath(d)
    src = os.path.join(d, name + '.iron')
    modes = []
    for m in (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict']):
        rc, _, err = pf_borrow.run_cmd([ironc, 'check'] + m + [src])
        modes.append([rc, re.findall(r'error\[(E\d{4})\]', err)])
    res['modes'] = modes
    if g.safe and res['status'] == 'clean':
        rc, out, _ = pf_borrow.run_cmd([os.path.join(d, name + '.bin')], timeout=60, cwd=d)
        if rc is None:
            rc, out, _ = pf_borrow.run_cmd([os.path.join(d, name + '.bin')], timeout=60, cwd=d)
        if rc != 0 or out != g.want_out:
            res['printed'] = f'rc={rc} printed {out!r}, computed {g.want_out!r}'


def area_ifacepay(g):
    """A pointer a method returns into the value of an interface place,
    used after the place took another value (#2124). The pointer borrows
    from the value, not from the place: B1 ends it where the place is
    changed, and the run stops at the read (`stale pointer dereference`,
    #2105).

    `place`: a local (`local`), a field of an object in a local (`field`),
    an element of a fixed array (`elem`), a field of a heap object
    (`heap`), a global (`global`), a `var` parameter (`param`).
    `maker`: bound to a `val` (`bind`), returned by a function that was
    handed the place as `var` (`helper`), stored in a field of a local
    (`store`), kept there by a function (`keep`), or an operand of a call
    whose later operand makes the change (`operand`), bound and then such
    an operand (`boundop`), or the pointer field of an object the method
    returns (`part`). An operand holds the pointer as it is, in an array
    literal, an enum value or a construction, or through a call that
    returns it (`op_array`, `op_enum`, `op_construct`, `op_through`); with
    `op_lambda` the change is a lambda written as an earlier operand that
    the callee runs before it reads the pointer.
    `change`: an assignment (`assign`), of a concrete object (`concrete`),
    a function the place is handed to as `var` (`callee`), a lambda a
    function runs (`closure`), a lambda held by a `val` and called
    (`heldfn`), the object or the array around the place assigned
    (`whole`), a function that assigns the field of the object it is
    handed (`fieldcallee`), `reverse()`, a function that assigns the global
    (`setg`), `take()`, an assignment through a view of the array (`view`).
    With `viaclosure` the read is in a lambda made after the change.
    The read comes after the change, in the same block, in a block of its
    own or in the next round of a loop; with `cond` the change is under a
    condition the checker cannot see through, and either outcome happens.

    Near misses (`g.safe`), which are exact: no change (`none`), the
    change of another place of the same type (`other`), the pointer made
    again after the change (`remade`), the read before the change
    (`before`).

    Not followed (`payload_getter`, BORROW-CHECK.md): the pointer comes
    out of a method of the object that holds the interface value."""
    g.family = 'ifacepay'
    place = g.pick('local', 'local', 'field', 'field', 'elem', 'heap', 'global', 'param')
    maker = g.pick('bind', 'bind', 'bind', 'helper', 'store', 'keep', 'operand', 'getter',
                   'boundop', 'part')
    viaclosure = g.chance(0.15)
    near = g.pick(None, None, None, 'none', 'other', 'remade', 'before')
    shape = g.pick('flat', 'flat', 'block', 'loop')
    cond = g.chance(0.2)
    if maker == 'getter' and place != 'field':
        maker = 'bind'
    if maker == 'getter':
        near = None
    if place in ('global', 'param') and near == 'other':
        near = 'none'
    changes = ['assign', 'assign', 'concrete', 'callee']
    if place in ('local', 'field', 'elem', 'global'):
        changes += ['closure']
    if place in ('local', 'global'):
        changes += ['heldfn']
    if place in ('field', 'elem'):
        changes += ['whole']
    if place == 'field':
        changes += ['fieldcallee']
    if place == 'elem':
        changes += ['reverse', 'view']
    if place == 'global':
        changes += ['setg']
    if place == 'local' and maker != 'operand' and near is None and shape == 'flat':
        changes += ['take']
    change = g.pick(*changes)
    if maker in ('operand', 'boundop'):
        # the change is the later operand: a function that assigns its
        # `var` parameter and returns a number
        change, shape, cond = 'callee', 'flat', False
        if near in ('remade', 'before'):
            near = 'none'
    if near == 'other' and change in ('whole', 'reverse', 'setg', 'heldfn', 'take'):
        change = 'assign'
    if change == 'view' and maker in ('helper', 'keep'):
        # (a `var` argument of the array while a view of it is live is
        # E0370 on every build)
        maker = 'bind'
    if maker not in ('bind', 'helper', 'part') or shape == 'loop':
        viaclosure = False

    g.tops.append("""object YPart {
    val p: *Int
    val n: Int
}
interface YShape {
    func first() -> *Int
    func part() -> YPart
}
object YDot impl YShape {
    val x: Int
    func first() -> *Int { return self.x }
    func part() -> YPart { return YPart(self.x, 1) }
}
object YCrate impl YShape {
    val a: Int
    val b: Int
    func first() -> *Int { return self.b }
    func part() -> YPart { return YPart(self.b, 2) }
}
func ymk(n: Int) -> YShape {
    if n % 2 == 0 { return YDot(n) }
    return YCrate(n + 100, n)
}
object YHold {
    var a: YShape
    var b: YShape
    init(x: Int, y: Int) {
        self.a = ymk(x)
        self.b = ymk(y)
    }
    func geta() -> *Int { return self.a.first() }
}
object YKeep {
    var p: ?*Int
    init() { self.p = null }
}
func yset(var s: YShape, n: Int) { s = ymk(n) }
func yseta(var h: YHold, n: Int) { h.a = ymk(n) }
func ysetb(var h: YHold, n: Int) { h.b = ymk(n) }
func yget(var s: YShape) -> *Int { return s.first() }
func ykeep(var k: YKeep, var s: YShape) { k.p = s.first() }
func yrun(f: func() -> Void) { f() }
func yshow(p: *Int, n: Int) { println("{p} {n}") }
func ybump(var s: YShape, n: Int) -> Int {
    s = ymk(n)
    return n
}
enum YEv {
    A(*Int),
    B
}
func ysame(p: *Int) -> *Int { return p }
func yfirst(xs: [*Int], n: Int) { println("{xs[0]} {n}") }
func yshove(e: YEv, n: Int) {
    match e {
        YEv.A(p) -> println("{p} {n}")
        YEv.B -> println("b")
    }
}
func yshowpart(w: YPart, n: Int) { println("{w.p} {n}") }
func yrunshow(f: func() -> Void, p: *Int) {
    f()
    println("{p}")
}
var yg: YShape = ymk(2)
var yg2: YShape = ymk(4)
func ysetg(n: Int) { yg = ymk(n) }""")

    L = Body()
    decl = {'local': 'var sh: YShape = ymk(2)\nvar sh2: YShape = ymk(4)',
            'field': 'var ho = YHold(2, 3)',
            'elem': 'var ar: [YShape; 2] = [ymk(2), ymk(3)]',
            'heap': 'var hp = heap YHold(2, 3)\ndefer free hp',
            'global': None, 'param': None}[place]
    at = {'local': 'sh', 'field': 'ho.a', 'elem': 'ar[0]', 'heap': 'hp.a', 'global': 'yg',
          'param': 's'}[place]
    other = {'local': 'sh2', 'field': 'ho.b', 'elem': 'ar[1]', 'heap': 'hp.b', 'global': 'yg2',
             'param': 's'}[place]
    if decl:
        L.line(decl)
    target = other if near == 'other' else at
    if change == 'heldfn':
        L.line(f'val yf = func() {{ {target} = ymk(5) }}')
    if change == 'view':
        L.line('val yv = ar.view_mut()')
    if maker in ('store', 'keep'):
        L.line('var kp = YKeep()')

    def make(first):
        if maker == 'bind':
            return f'{"var" if near == "remade" else "val"} p = {at}.first()' if first \
                else f'p = {at}.first()'
        if maker == 'helper':
            return f'{"var" if near == "remade" else "val"} p = yget({at})' if first \
                else f'p = yget({at})'
        if maker == 'getter':
            return 'val p = ho.geta()'
        if maker == 'part':
            return f'{"var" if near == "remade" else "val"} p = {at}.part().p' if first \
                else f'p = {at}.part().p'
        if maker == 'store':
            return f'kp.p = {at}.first()'
        return f'ykeep(kp, {at})'

    def read():
        if viaclosure:
            return 'val yc = func() { println("{p}") }\nyc()'
        if maker in ('bind', 'helper', 'getter', 'part'):
            return 'println("{p}")'
        return 'val q = kp.p\nif q != null {\n    println("{q}")\n}'

    def changed():
        t = target
        if change == 'assign':
            c = f'{t} = ymk(5)'
        elif change == 'concrete':
            c = f'{t} = YCrate(7, 8)'
        elif change == 'callee':
            c = f'yset({t}, 5)'
        elif change == 'closure':
            c = f'yrun(func() {{ {t} = ymk(5) }})'
        elif change == 'heldfn':
            c = 'yf()'
        elif change == 'whole':
            c = 'ho = YHold(5, 6)' if place == 'field' else 'ar = [ymk(5), ymk(6)]'
        elif change == 'fieldcallee':
            c = f'{"ysetb" if near == "other" else "yseta"}(ho, 5)'
        elif change == 'reverse':
            c = 'ar.reverse()'
        elif change == 'view':
            c = f'yv[{1 if near == "other" else 0}] = ymk(5)'
        elif change == 'setg':
            c = 'ysetg(5)'
        else:
            c = 'var yt = sh.take()\nyt = ymk(9)'
        if cond:
            c = f'if cond({g.k()}) {{\n' + '\n'.join('    ' + x for x in c.split('\n')) + '\n}'
        return c

    if maker in ('operand', 'boundop'):
        later = {None: f'ybump({at}, 5)', 'other': f'ybump({other}, 5)', 'none': '1'}[near]
        # how the operand holds the pointer: as it is, in an array
        # literal, an enum value or a construction, through a call that
        # returns it; or the change is a lambda written as an earlier
        # operand, which the callee runs before it reads the pointer
        wraps = ['plain', 'plain', 'array', 'enum', 'construct', 'through']
        if place in ('local', 'field', 'elem', 'global'):
            wraps += ['lambda']
        wrap = g.pick(*wraps)
        if maker == 'boundop':
            L.line(f'val p = {at}.first()')
        ptr = 'p' if maker == 'boundop' else f'{at}.first()'
        if wrap == 'array':
            L.line(f'yfirst([{ptr}], {later})')
        elif wrap == 'enum':
            L.line(f'yshove(YEv.A({ptr}), {later})')
        elif wrap == 'construct':
            L.line(f'yshowpart(YPart({ptr}, 1), {later})')
        elif wrap == 'through':
            L.line(f'yshow(ysame({ptr}), {later})')
        elif wrap == 'lambda':
            does = {None: f'{at} = ymk(5)', 'other': f'{other} = ymk(5)',
                    'none': 'println("none")'}[near]
            L.line(f'yrunshow(func() {{ {does} }}, {ptr})')
        else:
            L.line(f'yshow({ptr}, {later})')
        g.tag(f'op_{wrap}')
    elif shape == 'loop':
        L.line(make(True))
        if near == 'before':
            # (a read in the first round only is one the checker cannot
            # tell from a read in every round)
            L.line('{\n' + '\n'.join('    ' + x for x in read().split('\n')) + '\n}')
        L.line('var yi = 0')
        L.open('while yi < 2')
        if near != 'before':
            L.line('{\n' + '\n'.join('    ' + x for x in read().split('\n')) + '\n}')
        if near != 'none':
            L.line(changed())
        if near == 'remade':
            L.line(make(False))
        L.line('yi += 1')
        L.close()
    else:
        L.line(make(True))
        if near == 'before':
            L.line('{\n' + '\n'.join('    ' + x for x in read().split('\n')) + '\n}')
        if near != 'none':
            if shape == 'block':
                L.line('if true {\n' + '\n'.join('    ' + x for x in changed().split('\n')) + '\n}')
            else:
                L.line(changed())
        if near == 'remade':
            L.line(make(False))
        if near != 'before':
            L.line(read())

    b = Body()
    if place == 'param':
        body = '\n'.join(L.lines)
        g.tops.append(f'func ywork(var s: YShape) {{\n{body}\n}}')
        b.line('var sh: YShape = ymk(2)')
        b.line('ywork(sh)')
    else:
        b.lines = L.lines
    b.line('println("done")')
    g.tag(place, maker, change, shape, near or 'breaks', *(['cond'] if cond else []),
          *(['viaclosure'] if viaclosure else []),
          *(['payload_getter'] if maker == 'getter' else []),
          *(['repair_call'] if maker == 'keep' and near == 'remade' else []))
    g.safe = near is not None
    g.must = False
    g.maybe = cond
    return b


def area_viewenum(g):
    """A view kept as the payload of an enum (#2615).

    The hold of a view ends where the view is wrapped, so an enum value
    carried it past a change of its source and the arm that took it out
    read freed memory. The declaration of an enum with a view payload, and
    a value of a generic enum whose type argument is a view, are E0369 on
    every build (`g.expect == 'always'`).

    `decl` is how the enum comes to hold a view: `plain` (the payload type
    is written), `generic` (a generic enum whose payload type writes a
    view of its parameter), `param` (the payload is the type parameter and
    the value is made with a view). `payload` is the view: a `view` of the
    list, a writable one (`mut`), the `bytes` of a string, or a view
    `inside` the payload (a list of views, a tuple, an optional). `holder`
    is where the value goes: a `val`, the subject of the `match` itself
    (`temp`), a callee (`callee`), the result of a function (`made`), a
    list of enums (`list`), a global (`global`). `change` is what frees
    the storage: the function named (`call`), a function value (`value`),
    a method through an interface (`iface`).

    Near misses, accepted in every mode and clean under valgrind: the enum
    holds `positions` and the view is taken in the arm, after the change;
    the payload is a `copy` of the element; the payload is a function that
    takes a view (`func`), run on a list of the arm's own; a generic enum
    holds a `list` of its own."""
    g.family = 'viewenum'
    top(g, 'func vename(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
    top(g, 'var vexs: [String] = [vename(1), vename(2)]')
    top(g, 'var vetext: String = vename(3)')
    top(g, 'func vegrow() {\n    for i in range(100) {\n        vexs.push(vename(i))\n    }\n'
           '    vetext = vename(4)\n}')
    change = g.pick('call', 'call', 'value', 'iface')
    b = Body()
    if change == 'value':
        b.line('val vechange = vegrow')
        CH = 'vechange()'
    elif change == 'iface':
        top(g, 'interface VEChanger {\n    func run()\n}')
        top(g, 'object VEGrower impl VEChanger {\n    val n: Int\n    func run() {\n        vegrow()\n    }\n}')
        b.line('var vechange: VEChanger = VEGrower(1)')
        CH = 'vechange.run()'
    else:
        CH = 'vegrow()'
    near = g.pick(None, None, None, 'positions', 'copy', 'func', 'list')
    if near:
        g.tag('viewenum', near, change)
        if near == 'positions':
            top(g, 'enum VEWin {\n    Over(Int, Int),\n    Closed,\n}')
            b.line('val w = VEWin.Over(0, 2)')
            b.line(CH)
            b.line('match w {\n    VEWin.Over(first, end) -> {\n        val v = vexs.view()\n'
                   '        println("{v[first].upper()} {end - first} {v.len()}")\n    }\n'
                   '    VEWin.Closed -> {}\n}')
        elif near == 'copy':
            top(g, 'enum VEOpt[T] {\n    Some(T),\n    Nothing,\n}')
            b.line('val w = VEOpt.Some(vexs[0])')
            b.line(CH)
            b.line('match w {\n    VEOpt.Some(s) -> {\n        println(s.upper())\n    }\n'
                   '    VEOpt.Nothing -> {}\n}')
        elif near == 'func':
            top(g, 'enum VERead {\n    With(func(View[String]) -> Int),\n    Without,\n}')
            top(g, 'func vetotal(v: View[String]) -> Int {\n    var n = 0\n'
                   '    for i in range(v.len()) {\n        n += v[i].len()\n    }\n    return n\n}')
            b.line('val w = VERead.With(vetotal)')
            b.line(CH)
            b.line('match w {\n    VERead.With(f) -> {\n        val own: [String] = [vename(5), vename(6)]\n'
                   '        println("{f(own.view())}")\n    }\n    VERead.Without -> {}\n}')
        else:
            top(g, 'enum VEOpt[T] {\n    Some(T),\n    Nothing,\n}')
            b.line('val w: VEOpt[[String]] = VEOpt.Some([vename(5)])')
            b.line(CH)
            b.line('match w {\n    VEOpt.Some(l) -> {\n        println(l[0].upper())\n    }\n'
                   '    VEOpt.Nothing -> {}\n}')
        b.line('println("{vexs.len()} {vetext.len()}")')
        g.safe = True
        g.must = False
        g.expect = 'safe'
        g.code = 'E0369'
        return b

    decl = g.pick('plain', 'plain', 'generic', 'param')
    payload = g.pick('view', 'view', 'mut', 'bytes', 'inside')
    holder = g.pick('val', 'val', 'temp', 'callee', 'made', 'list', 'global')
    if decl == 'generic' and holder == 'temp':
        holder = 'val'     # nothing gives the subject its type argument
    g.tag('viewenum', decl, payload, holder, change, 'breaks')
    inside = g.pick('list', 'tuple', 'optional') if payload == 'inside' else None
    elem = 'UInt8' if payload == 'bytes' else 'String'
    vt = {'view': 'View[String]', 'mut': 'ViewMut[String]', 'bytes': 'Bytes',
          'inside': {'list': '[View[String]]', 'tuple': '(Int, View[String])',
                     'optional': 'View[String]?', None: ''}[inside]}[payload]
    gt = {'view': 'View[T]', 'mut': 'ViewMut[T]', 'bytes': 'Bytes',
          'inside': {'list': '[View[T]]', 'tuple': '(Int, View[T])',
                     'optional': 'View[T]?', None: ''}[inside]}[payload]
    make = {'view': 'vexs.view()', 'mut': 'vexs.view_mut()', 'bytes': 'vetext.bytes()',
            'inside': {'list': '[vexs.view()]', 'tuple': '(1, vexs.view())',
                       'optional': 'vexs.view()', None: ''}[inside]}[payload]
    read = {'view': 'println(v[0].upper())', 'mut': 'println(v[0].upper())',
            'bytes': 'println("{v[0]}")',
            'inside': {'list': 'println(v[0][0].upper())', 'tuple': 'val (n, t) = v\nprintln("{n} {t[0].upper()}")',
                       'optional': 'if v != null {\n    println(v[0].upper())\n}',
                       None: ''}[inside]}[payload]
    if decl == 'plain':
        top(g, f'enum VEKept {{\n    Has({vt}),\n    Nothing,\n}}')
        ET = 'VEKept'
    elif decl == 'generic':
        top(g, f'enum VEKept[T] {{\n    Has({gt}),\n    Nothing,\n}}')
        ET = f'VEKept[{elem}]'
    else:
        top(g, 'enum VEKept[T] {\n    Has(T),\n    Nothing,\n}')
        ET = f'VEKept[{vt}]'
    value = f'VEKept.Has({make})'
    arm = 'VEKept.Has(v) -> {\n        ' + ind(read, 2) + '\n    }\n    VEKept.Nothing -> {}\n}'
    if holder == 'val':
        b.line(f'val w: {ET} = {value}' if decl == 'generic' else f'val w = {value}')
        b.line(CH)
        b.line('match w {\n    ' + arm)
    elif holder == 'temp':
        b.line(f'match {value} {{\n    VEKept.Has(v) -> {{\n        {CH}\n        ' + ind(read, 2) +
               '\n    }\n    VEKept.Nothing -> {}\n}')
    elif holder == 'callee':
        top(g, f'func veshow(w: {ET}) {{\n    vegrow()\n    match w {{\n        ' + ind(arm) + '\n}')
        b.line(f'veshow({value})')
    elif holder == 'made':
        top(g, f'func vemake() -> {ET} {{\n    return {value}\n}}')
        b.line('val w = vemake()')
        b.line(CH)
        b.line('match w {\n    ' + arm)
    elif holder == 'list':
        b.line(f'var ws: [{ET}] = []')
        b.line(f'ws.push({value})')
        b.line(CH)
        b.line('match ws[0] {\n    ' + arm)
    else:
        top(g, f'var vekept: {ET} = VEKept.Nothing')
        b.line(f'vekept = {value}')
        b.line(CH)
        b.line('match vekept {\n    ' + arm)
    b.line('println("{vexs.len()} {vetext.len()}")')
    g.safe = False
    g.must = False
    g.expect = 'always'
    g.code = 'E0369'
    return b


def area_viewlambda(g):
    """A lambda is held to the view rules of a signature (#2640).

    A call through a function value gives its result the one view, String
    or list argument as its source, so a lambda keeps to what a named
    function is held to. Every break is E0369 on every build
    (`g.expect == 'always'`).

    `rule` is what the lambda breaks: it returns a view and has `two`
    sources; its result type holds a view (`result`, an optional); its
    parameter type does (`param`); it returns a view of a `local` of its
    own; written as an argument, it returns a view it borrows from the
    function around it (`borrowed`), or a `var` that holds that view on
    one path and the parameter on another (`joined`). `kind` is the view:
    a `view` of a list of strings or the `bytes` of a string. `where` is
    where the lambda is written: bound to a `val`, given as an argument
    (`arg`), in the initializer of a `global`, `called` where it is
    written, in a `method`.

    Near misses, accepted in every mode and clean under valgrind: the
    lambda returns a `slice` of its one parameter; it `reads` two views
    and returns a number; it returns the bytes of a `literal` on one path;
    written as an argument it reads a borrowed view and returns its
    parameter (`borrowed`); a `var` held the borrowed view and holds the
    parameter where it is returned (`rebound`)."""
    g.family = 'viewlambda'
    top(g, 'func vlname(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
    top(g, 'var vlxs: [String] = [vlname(1), vlname(2)]')
    top(g, 'var vltext: String = vlname(3)')
    top(g, 'func vlgrow() {\n    for i in range(100) {\n        vlxs.push(vlname(i))\n    }\n'
           '    vltext = vlname(4)\n}')
    kind = g.pick('view', 'view', 'bytes')
    bytes_ = kind == 'bytes'
    PT = 'String' if bytes_ else 'View[String]'
    RT = 'Bytes' if bytes_ else 'View[String]'
    CONV = '.bytes()' if bytes_ else ''
    OWN_DECL = 'val own: String = vlname(8)' if bytes_ else 'val own: [String] = [vlname(8), vlname(9)]'
    OWN = 'own' if bytes_ else 'own.view()'            # a source of the caller's own
    GLOB = 'vltext' if bytes_ else 'vlxs.view()'       # the source the change frees
    GLOBV = 'vltext.bytes()' if bytes_ else 'vlxs.view()'
    READ = 'println("{v[0]}")' if bytes_ else 'println(v[0].upper())'
    b = Body()

    def place(where, lam, ftype, use):
        """Write the lambda `lam` (of type `ftype`) at `where` and the
        lines of `use(F)` where it is called as F."""
        if where == 'val':
            b.line(f'val f = {lam}')
            for l in use('f'):
                b.line(l)
        elif where == 'arg':
            top(g, f'func vluse(f: {ftype}) {{\n    ' + ind('\n'.join(use('f'))) + '\n}')
            b.line(f'vluse({lam})')
        elif where == 'global':
            top(g, f'val vlheld = {lam}')
            for l in use('vlheld'):
                b.line(l)
        elif where == 'called':
            for l in use(f'({lam})'):
                b.line(l)
        else:
            top(g, 'object VLReader {\n    val id: Int\n\n    func first() {\n        val f = ' + ind(lam, 2) +
                   '\n        ' + ind('\n'.join(use('f')), 2) + '\n    }\n}')
            b.line('VLReader(1).first()')

    near = g.pick(None, None, None, 'slice', 'reads', 'literal', 'borrowed', 'rebound')
    if near:
        if near == 'literal':
            bytes_ = True
            PT, RT, CONV = 'String', 'Bytes', '.bytes()'
            OWN_DECL, OWN = 'val own: String = vlname(8)', 'own'
        where = g.pick('val', 'arg', 'global', 'called', 'method')
        if near in ('borrowed', 'rebound'):
            where = 'arg'
        g.tag('viewlambda', near, 'bytes' if bytes_ else 'view', where)
        part = 'p.bytes().slice(0, 4)' if bytes_ else 'p.slice(0, 1)'
        if near == 'slice':
            place(where, f'func(p: {PT}) -> {RT} {{\n    return {part}\n}}', f'func({PT}) -> {RT}',
                  lambda F: [OWN_DECL, f'val n = {F}({OWN}).len()', 'vlgrow()', 'println("{n}")'])
        elif near == 'reads':
            place(where, f'func(p: {PT}, q: {PT}) -> Int {{\n    return p.len() + q.len()\n}}',
                  f'func({PT}, {PT}) -> Int',
                  lambda F: [OWN_DECL, f'val n = {F}({OWN}, {OWN})', 'vlgrow()', 'println("{n}")'])
        elif near == 'literal':
            place(where, 'func(p: String) -> Bytes {\n    if p.len() == 0 {\n        return "empty".bytes()\n    }\n'
                         '    return p.bytes()\n}', 'func(String) -> Bytes',
                  lambda F: [OWN_DECL, f'val n = {F}({OWN}).len()', 'vlgrow()', 'println("{n}")'])
        else:
            top(g, f'func vlshow(f: func({PT}) -> {RT}) {{\n    {OWN_DECL}\n    val n = f({OWN}).len()\n'
                   '    vlgrow()\n    println("{n}")\n}')
            b.line('val mine: String = vlname(5)' if bytes_ else 'val mine: [String] = [vlname(5), vlname(6)]')
            b.line('val cap = mine.bytes()' if bytes_ else 'val cap = mine.view()')
            if near == 'borrowed':
                b.line(f'vlshow(func(q) {{\n    if cap.len() > 100 {{\n        return {part.replace("p.", "q.")}\n    }}\n'
                       f'    return q{CONV}\n}})')
            else:
                b.line(f'vlshow(func(q) {{\n    var r = cap\n    r = q{CONV}\n    return r\n}})')
            b.line('println("{cap.len()}")')
        b.line('println("{vlxs.len()} {vltext.len()}")')
        g.safe = True
        g.must = False
        g.expect = 'safe'
        g.code = 'E0369'
        return b

    rule = g.pick('two', 'two', 'result', 'param', 'local', 'borrowed', 'joined')
    where = g.pick('val', 'arg', 'global', 'called', 'method')
    if rule in ('borrowed', 'joined'):
        where = 'arg'
    g.tag('viewlambda', rule, kind, where, 'breaks')
    if rule == 'two':
        place(where, f'func(p: {PT}, q: {PT}) -> {RT} {{\n    return q{CONV}\n}}', f'func({PT}, {PT}) -> {RT}',
              lambda F: [OWN_DECL, f'val v = {F}({OWN}, {GLOB})', 'vlgrow()', READ])
    elif rule == 'result':
        place(where, f'func(p: {PT}) -> {RT}? {{\n    return p{CONV}\n}}', f'func({PT}) -> {RT}?',
              lambda F: [f'val v = {F}({GLOB})', 'vlgrow()', 'println("{v != null}")'])
    elif rule == 'param':
        place(where, f'func(p: {RT}?) -> Int {{\n    vlgrow()\n    if p != null {{\n        return p.len()\n    }}\n'
                     '    return 0\n}', f'func({RT}?) -> Int',
              lambda F: [f'val n = {F}({GLOBV})', 'println("{n}")'])
    elif rule == 'local':
        made = 'val t = vlname(7)\n    return t.bytes()' if bytes_ else \
               'val t = [vlname(6), vlname(7)]\n    return t.view()'
        place(where, f'func(p: {PT}) -> {RT} {{\n    {made}\n}}', f'func({PT}) -> {RT}',
              lambda F: [OWN_DECL, f'val v = {F}({OWN})', READ])
    else:
        top(g, f'func vlshow(f: func({PT}) -> {RT}) {{\n    {OWN_DECL}\n    val v = f({OWN})\n'
               f'    vlgrow()\n    {READ}\n}}')
        b.line(f'val cap = {GLOBV}')
        if rule == 'borrowed':
            b.line('vlshow(func(q) {\n    return cap\n})')
        else:
            b.line(f'vlshow(func(q) {{\n    var r = q{CONV}\n    if q.len() > 1 {{\n        r = cap\n    }}\n'
                   '    return r\n})')
    b.line('println("{vlxs.len()} {vltext.len()}")')
    g.safe = False
    g.must = False
    g.expect = 'always'
    g.code = 'E0369'
    return b


def area_viewglobal(g):
    """The initializer of a global is held to the view rules (#2639).

    The view check and the structural rule walked function and method
    declarations only, so a lambda written in the initializer of a global,
    and a call written there, were checked by none of the view rules; and
    a call of a global `val` bound to a lambda was taken to change nothing
    (the lambda is written in no function, so no function listed what it
    changes).

    `where` is where the code is: a lambda bound to a global `val` or
    `var`, an element of a global `list` of functions, a `field` of a
    global object, the result of a global lambda (`nested`), an argument
    of a call in the initializer (`arg`), the initializer itself
    (`direct`), or a function that calls a global `val` bound to a lambda
    (`caller`); `returns` is a lambda that returns a view, in a global
    or in the function, which is held to the rule of a function that
    returns one (E0369 on every build: it takes no list, another list
    than the one it returns a view of, or two). `what` is the mistake: a view read after a callee grew
    the list (`hold`, E0377 with the checker), after a change by name
    (`named`, E0370 on every build), a view kept in a tuple, a list or an
    optional (`type`, E0369 on every build), a loop over the list under
    which a callee grows it (`loop`, E0377 with the checker; the run
    stops at the pin of the loop).

    Near misses, accepted in every mode and clean under valgrind: the
    view is read `before` the change, the element is a `copy`, the view
    is taken `after` the change, the lambda only `reads`; and for
    `caller`, the function holds a view of a `local` list nothing else
    refers to while the global lambda grows the global one."""
    g.family = 'viewglobal'
    top(g, 'func vgname(i: Int) -> String {\n    return "name number {i} long enough for the heap"\n}')
    top(g, 'var vgxs: [String] = [vgname(1), vgname(2)]')
    top(g, 'func vggrow() {\n    for i in range(100) {\n        vgxs.push(vgname(i))\n    }\n}')
    where = g.pick('val', 'val', 'var', 'list', 'field', 'nested', 'arg', 'direct', 'caller', 'caller',
                   'returns')
    near = g.pick(None, None, None, 'before', 'copy', 'after', 'reads')
    b = Body()
    if where == 'caller':
        what = g.pick('hold', 'loop', 'given')
        top(g, 'val vgchange: func() -> Void = func() {\n    vggrow()\n}')
        top(g, 'val vgread: func(View[String]) -> String = func(v: View[String]) -> String {\n'
               '    vggrow()\n    return v[0].upper()\n}')
        if near:
            near = 'local'
            g.tag('viewglobal', where, what, near)
            b.line('val own: [String] = [vgname(5), vgname(6)]')
            if what == 'loop':
                b.line('var n = 0')
                b.line('for s in own {\n    vgchange()\n    n += s.upper().len()\n}')
                b.line('println("{n}")')
            else:
                b.line('val v = own.view()')
                b.line('vgchange()')
                b.line('println(v[0].upper())')
            b.line('println("{vgxs.len()}")')
            g.safe = True
            g.must = False
            g.expect = 'safe'
            g.code = 'E0377'
            return b
        g.tag('viewglobal', where, what, 'breaks')
        if what == 'hold':
            b.line('val v = vgxs.view()')
            b.line('vgchange()')
            b.line('println(v[0].upper())')
        elif what == 'loop':
            b.line('var n = 0')
            b.line('for s in vgxs {\n    vgchange()\n    n += s.upper().len()\n}')
            b.line('println("{n}")')
        else:
            b.line('println(vgread(vgxs.view()))')
        g.safe = False
        g.must = False
        g.expect = 'checker'
        g.code = 'E0377'
        return b

    if where == 'returns':
        # a lambda that returns a view: held to the rule of a function
        # that does (one view, String or list parameter, and the result
        # comes from it)
        if near:
            near = 'slice'
            g.tag('viewglobal', where, near)
            top(g, 'val vghead: func(View[String]) -> View[String] = func(v: View[String]) -> View[String] {\n'
                   '    return v.slice(0, 1)\n}')
            b.line('val own: [String] = [vgname(5), vgname(6)]')
            b.line('val h = vghead(own.view())')
            b.line('vggrow()')
            b.line('println("{h[0].upper()} {vgxs.len()}")')
            g.safe = True
            g.must = False
            g.expect = 'safe'
            g.code = 'E0369'
            return b
        what = g.pick('none', 'none', 'other', 'two', 'local')
        g.tag('viewglobal', where, what, 'breaks')
        if what == 'none':
            top(g, 'val vgwin: func() -> View[String] = func() -> View[String] {\n    return vgxs.view()\n}')
            b.line('val v = vgwin()')
        elif what == 'other':
            top(g, 'val vgwin: func(View[String]) -> View[String] = func(v: View[String]) -> View[String] {\n'
                   '    return vgxs.view()\n}')
            b.line('val own: [String] = [vgname(5)]')
            b.line('val v = vgwin(own.view())')
        elif what == 'two':
            top(g, 'val vgwin: func([String], [String]) -> View[String] = '
                   'func(a: [String], c: [String]) -> View[String] {\n    return vgxs.view()\n}')
            b.line('val own: [String] = [vgname(5)]')
            b.line('val v = vgwin(own, own)')
        else:
            # written in the function: the lambda returns a view of a
            # list of its own, which ends with the call
            b.line('val win = func() -> View[String] {\n    val mine: [String] = [vgname(8), vgname(9)]\n'
                   '    return mine.view()\n}')
            b.line('val v = win()')
        b.line('vggrow()')
        b.line('println("{v[0].upper()} {vgxs.len()}")')
        g.safe = False
        g.must = False
        g.expect = 'always'
        g.code = 'E0369'
        return b

    if where == 'direct':
        # no lambda: the call is the initializer
        what = g.pick('hold', 'index', 'loop', 'type', 'named')
        top(g, 'func vguse(n: Int) -> Int {\n    return n\n}')
        top(g, 'func vgtotal(v: View[String], f: func() -> Void) -> Int {\n    var n = 0\n'
               '    for s in v {\n        f()\n        n += s.upper().len()\n    }\n    return n\n}')
        top(g, 'func vgpop() {\n    vgxs.pop()\n}')
        top(g, 'func vgnothing() {\n}')
        if near:
            near = 'reads'
            g.tag('viewglobal', where, what, near)
            top(g, 'func vglen(v: View[String]) -> Int {\n    var n = 0\n'
                   '    for i in range(v.len()) {\n        n += v[i].len()\n    }\n    return n\n}')
            init = {'hold': 'vglen(vgxs.view())', 'index': 'vgxs.view()[vguse(0)].len()',
                    'loop': 'vgtotal(vgxs.view(), vgnothing)', 'type': 'vguse(vgxs.view().len())',
                    'named': 'vgtotal(vgxs.view(), func() {\n    println("round")\n})'}[what]
            top(g, f'val vgz: Int = {init}')
            b.line('println("{vgz} {vgxs.len()}")')
            g.safe = True
            g.must = False
            g.expect = 'safe'
            g.code = 'E0377'
            return b
        g.tag('viewglobal', where, what, 'breaks')
        top(g, 'func vgpeek(v: View[String]) -> Int {\n    vggrow()\n    return v[0].len()\n}')
        top(g, 'func vgfirst() -> Int {\n    vggrow()\n    return 0\n}')
        init = {'hold': 'vgpeek(vgxs.view())', 'index': 'vgxs.view()[vgfirst()].len()',
                'loop': 'vgtotal(vgxs.view(), vgpop)', 'type': 'vguse([vgxs.view()].len())',
                'named': 'vgtotal(vgxs.view(), func() {\n    vgxs.pop()\n})'}[what]
        top(g, f'{g.pick("val", "var")} vgz: Int = {init}')
        b.line('println("{vgz} {vgxs.len()}")')
        g.safe = False
        g.must = False
        # `loop`: the function given pops under the loop over the view. The
        # slot a list hands out is left zeroed (IRON_SLOT_LEFT, #2772), so
        # the later round reads an empty string and no freed memory.
        # Rejected all the same.
        g.stale_only = what == 'loop'
        g.expect = 'always' if what in ('type', 'named') else 'checker'
        g.code = {'type': 'E0369', 'named': 'E0370'}.get(what, 'E0377')
        return b

    what = g.pick('hold', 'hold', 'named', 'type', 'loop')
    if near:
        if where == 'var':
            where = 'val'      # a call of a global `var` is a function value that may be replaced
        g.tag('viewglobal', where, near)
        body = {'before': 'val v = vgxs.view()\nval s = v[0].upper()\nvggrow()\nreturn s',
                'copy': 'val s = vgxs[0]\nvggrow()\nreturn s.upper()',
                'after': 'vggrow()\nval v = vgxs.view()\nreturn v[0].upper()',
                'reads': 'val v = vgxs.view()\nreturn "{v.len()} {v[0].upper()}"'}[near]
    else:
        g.tag('viewglobal', where, what, 'breaks')
        kept = g.pick('tuple', 'list', 'optional')
        body = {'hold': 'val v = vgxs.view()\nvggrow()\nreturn v[0].upper()',
                'named': 'val v = vgxs.view()\nvgxs.push(vgname(7))\n'
                         'for i in range(100) {\n    vgxs.push(vgname(i))\n}\nreturn v[0].upper()',
                'type': {'tuple': 'val t = (vgxs.view(), 1)\nvggrow()\nreturn "{vgxs.len()}"',
                         'list': 'val t = [vgxs.view()]\nvggrow()\nreturn t[0][0].upper()',
                         'optional': 'val t: View[String]? = vgxs.view()\nvggrow()\nreturn "{vgxs.len()}"'}[kept],
                'loop': 'var n = 0\nfor s in vgxs {\n    vggrow()\n    n += s.upper().len()\n}\nreturn "{n}"'}[what]
        if what == 'type':
            g.tag(kept)
    lam = 'func() -> String {\n    ' + ind(body) + '\n}'
    if where in ('val', 'var'):
        top(g, f'{where} vgf: func() -> String = {lam}')
        if where == 'var':
            # (a call of a global `var` in an argument is the operand rule's)
            b.line('val f = vgf')
            b.line('println(f())')
        else:
            b.line('println(vgf())')
    elif where == 'list':
        top(g, 'val vgfs: [func() -> String] = [\n    func() -> String {\n        return "first"\n    },\n    '
               + ind(lam) + ',\n]')
        b.line('println(vgfs[1]())')
    elif where == 'field':
        top(g, 'object VGKeep {\n    val h: func() -> String\n}')
        top(g, f'val vgkeep: VGKeep = VGKeep({lam})')
        b.line('println(vgkeep.h())')
    elif where == 'nested':
        top(g, 'val vgmake: func() -> func() -> String = func() -> func() -> String {\n    return '
               + ind(lam) + '\n}')
        b.line('val f = vgmake()')
        b.line('println(f())')
    else:
        top(g, 'func vgrun(f: func() -> String) -> String {\n    return f()\n}')
        top(g, f'val vgran: String = vgrun({lam})')
        b.line('println(vgran)')
    b.line('println("{vgxs.len()}")')
    g.must = False
    if near:
        g.safe = True
        g.expect = 'safe'
        g.code = 'E0377'
    else:
        g.safe = False
        g.expect = 'always' if what in ('named', 'type') else 'checker'
        g.code = {'named': 'E0370', 'type': 'E0369'}.get(what, 'E0377')
    return b


AREAS = {'lang': area_lang, 'iter2': area_iter, 'conc': area_conc, 'shapes': area_shapes,
         'views': area_views, 'comptime': area_comptime, 'stdlib': area_stdlib}
# against the 11 of pf_borrow's own families (life 5, iter 3, consume 2,
# pinned 1)
WEIGHTS = {'lang': 6, 'iter2': 4, 'conc': 3, 'shapes': 3, 'views': 2, 'comptime': 2, 'stdlib': 2}
def area_viewparam(g):
    """A view of a parameter is a view of the caller's place (#2781).

    A String of at most 23 bytes, an array of fixed size and a bounded
    vector keep their bytes in the value, so a function that returns
    `p.bytes()` or `p.view()` of such a parameter is given the place the
    caller read the argument from, and the view is of that place. `kind`
    is the value: a `short` or a `long` String, an `array` of two
    Strings, a bounded vector (`bvec`). `reach` is the place: a `global`,
    a `field` of a global object, an `elem` of a global list, a `local`.
    `form` is how the function is reached: a `func`, a `chain` of two, a
    `method`, a function value (`fnvalue`), a `lambda`, an interface
    (`iface`).

    Breaks, E0377 on every build (`g.expect == 'always'`): the place is
    given another value while the call runs, by the `callee`, by a
    `later` operand, by a function `given` to the call (a closure for a
    local), through a `var` argument of a later operand (`varg`, a local).

    Near misses, accepted in every mode and clean under valgrind, and the
    view holds what the place holds (the program asserts it after calls
    that write over the stack the callee used): nothing changes the place
    (`none`); the callee, or the function it is given, changes an `other`
    place; the argument is a `copied` local and the place it was copied
    from changes during the call. A function value may run anything, so
    a place it can reach (all but a local) given to one that returns a
    view is E0377 on every build whatever it does (`unknown`)."""
    g.family = 'viewparam'
    top(g, 'func vpshort(i: Int) -> String {\n    return "s{i}"\n}')
    top(g, 'func vplong(i: Int) -> String {\n    return "a line number {i} long enough for the heap"\n}')
    top(g, 'func vpsmash(n: Int) -> Int {\n    if n == 0 {\n        return 0\n    }\n'
           '    val t = "smash {n} over the frame"\n    return t.len() + vpsmash(n - 1)\n}')
    kind = g.pick('short', 'short', 'long', 'array', 'bvec')
    reach = g.pick('global', 'field', 'elem', 'local')
    form = g.pick('func', 'chain', 'method', 'fnvalue', 'lambda', 'iface')
    if kind in ('short', 'long'):
        T, RT, VIEW = 'String', 'Bytes', 'p.bytes()'
        make = (lambda i: f'vpshort({i})') if kind == 'short' else (lambda i: f'vplong({i})')
        check = lambda i: f'v.to_string() == {make(i)}'
    else:
        T = '[String; 2]' if kind == 'array' else '[String; <=4]'
        RT, VIEW = 'View[String]', 'p.view()'
        make = lambda i: f'[vplong({i}), vpshort({i})]'
        check = lambda i: f'v.len() == 2 and v[0] == vplong({i}) and v[1] == vpshort({i})'
    b = Body()
    top(g, f'var vpother: {T} = {make(5)}')
    if reach == 'global':
        top(g, f'var vpg: {T} = {make(1)}')
        P = 'vpg'
    elif reach == 'field':
        top(g, f'object VPBox {{\n    var s: {T}\n\n    init(s: {T}) {{\n        self.s = s\n    }}\n}}')
        top(g, f'var vpo = VPBox({make(1)})')
        P = 'vpo.s'
    elif reach == 'elem':
        top(g, f'var vpl: [{T}] = [{make(1)}, {make(3)}]')
        P = 'vpl[0]'
    else:
        b.line(f'var x: {T} = {make(1)}')
        P = 'x'

    near = g.pick(None, None, 'none', 'other', 'copied')
    if near:
        brk = None
        how = g.pick('callee', 'given') if near != 'none' else 'quiet'
        if near == 'copied' and reach == 'local':
            how = 'given'
    else:
        how = brk = g.pick('varg', 'given') if reach == 'local' else g.pick('callee', 'later', 'given')
    # what the change is of, and the statement that makes it
    target = 'vpother' if near == 'other' else P
    change = f'{target} = {make(2)}'
    if kind == 'bvec' and near != 'other' and g.pick(True, False):
        change = f'{target}.clear()'
    named = how in ('callee', 'later') or (how == 'given' and reach != 'local')
    if named:
        top(g, f'func vpchange() -> Int {{\n    {change}\n    return 1\n}}')
    if how == 'varg':
        top(g, f'func vpreplace(var t: {T}) -> Int {{\n    t = {make(2)}\n    return 1\n}}')
    top(g, 'func vpone() -> Int {\n    return vpsmash(3) - vpsmash(3) + 1\n}')
    # the callee: its extra parameter, what it runs before it returns the
    # view, and the extra argument
    if how == 'callee':
        extra, pre, arg = '', 'val k = vpchange()', ''
    elif how == 'given':
        extra, pre = ', between: func() -> Int', 'val k = between()'
        # a closure may only borrow a global list: the change is in a
        # function the lambda calls, and in the closure for a local
        arg = ', func() -> Int {\n    return vpchange()\n}' if named else \
            f', func() -> Int {{\n    {change}\n    return 1\n}}'
    else:
        extra, pre = ', n: Int', 'var k = 0\n    while k < n {\n        k += 1\n    }'
        arg = {'later': ', vpchange()', 'varg': ', vpreplace(x)', 'quiet': ', vpone()'}[how]
    ETYPE = extra.split(': ', 1)[1] if extra else ''
    sig = f'(p: {T}{extra}) -> {RT}'
    body = f'{{\n    val w = {VIEW}\n    {pre}\n    return w.slice(k - 1, w.len())\n}}'
    FTYPE = f'func({T}{", " + ETYPE if ETYPE else ""}) -> {RT}'
    src = P
    if near == 'copied':
        b.line(f'val c = {P}')
        src = 'c'
    call_args = f'({src}{arg})'
    wrap = False
    if form in ('func', 'chain', 'fnvalue'):
        top(g, f'func vpof{sig} {body}')
        F = 'vpof'
        if form == 'chain':
            pass_ = ', between' if how == 'given' else (', n' if extra else '')
            top(g, f'func vpouter{sig} {{\n    return vpof(p{pass_})\n}}')
            F = 'vpouter'
        elif form == 'fnvalue':
            b.line('val f = vpof')
            F = 'f'
    elif form == 'lambda':
        b.line(f'val f: {FTYPE} = func{sig} {body}')
        F = 'f'
    else:
        if form == 'iface':
            top(g, f'interface VPWin {{\n    readonly func of{sig}\n}}')
        impl = ' impl VPWin' if form == 'iface' else ''
        top(g, f'object VPTool{impl} {{\n    val id: Int\n\n    readonly func of{sig} ' + ind(body) + '\n}')
        if form == 'iface':
            b.line('val ws: [VPWin] = [VPTool(1)]')
            b.open('for t in ws')
            wrap = True
            F = 't.of'
        else:
            b.line('val tool = VPTool(1)')
            F = 'tool.of'
    # A function value may run anything: a place that it can reach (a
    # global, a field or an element of one) is not given to one that
    # returns a view of it.
    unknown = form == 'fnvalue' and reach != 'local' and near in ('none', 'other')
    if unknown:
        near = None
        brk = 'unknown'
    b.line(f'val v = {F}{call_args}')
    b.line('val d = vpsmash(24)')
    b.line('println("{d} {vplong(7)} {vpshort(8)}")')
    if near:
        b.line(f'assert({check(1)}, "the view holds what the place holds")')
    b.line('println("{v.len()}")')
    if wrap:
        b.close()
    g.tag('viewparam', kind, reach, form, near or brk, *([] if near else ['breaks']))
    g.safe = bool(near)
    g.must = False
    g.expect = 'safe' if near else 'always'
    g.code = 'E0377'
    return b


def area_viewcall(g):
    """An element reached through a view that a call borrows until it
    returns, while the callee changes what the view is a view of (#2747).
    A call that is given the address of an element of a list holds the
    list; reached through a view (`v[0]`) the element started no hold, and
    a view pins nothing, so the callee read freed memory.

    `src` is what the view is of: `list` (a global list of objects),
    `field` (a list in a global object), `inner` (a list in an element of a
    global list). `operand` is how the call borrows the element: its
    address for a pointer parameter (`ptr`), the address of a field of it
    (`ptr_field`), the receiver of a method (`receiver`), a `var` parameter
    (`var_param`); the last two write, and take a `var` view. `vk` is the
    view: bound to a `val`, a `slice`, a `var` bound once, a `var` assigned
    on a branch (`var2`), a parameter of a function that makes the call
    (`param`), the parameter of a lambda that a function calls with a view
    (`lambda`). `via` is who makes the change while the callee has the
    element: the `callee` itself, a function it calls (`callee2`), a
    function it is `given` by name, a `closure` it is given, a method it
    calls through an interface (`iface`). `change`: the list `grow`s, is
    `clear`ed or `replace`d, the object around it is replaced (`around`),
    the list around the element loses it (`outer_clear`).

    `g.expect`: `checker` for a break, which a default build accepts, the
    checker rejects (E0377) and which reads freed memory when it runs
    (PF_BORROW_MEMCHECK; a list that is `clear`ed leaves its slots zeroed
    and reads none, `g.stale_only`); `safe` for a near miss, accepted in
    every mode and clean: `other` (the twin of the source is changed),
    `after` (the change is made when the call has returned and the view is
    not read again), `inplace` (a field of the element is given another
    value where it sits, under a pointer)."""
    g.family = 'elemwrite'
    src = g.pick('list', 'list', 'field', 'inner')
    operand = g.pick('ptr', 'ptr', 'ptr_field', 'receiver', 'var_param')
    vk = g.pick('val', 'val', 'slice', 'var', 'var2', 'param', 'lambda')
    via = g.pick('callee', 'callee', 'callee2', 'given', 'closure', 'iface')
    near = g.pick(None, None, None, None, 'other', 'after', 'inplace')
    writes = operand in ('receiver', 'var_param')
    if writes and vk not in ('var', 'var2'):
        vk = g.pick('var', 'var2')
    if near == 'other' and vk == 'var2':
        # the `var` is a view of the twin on the other branch
        vk = 'var' if writes else 'val'
    if near == 'inplace' and writes:
        # a value that is written in place is held by the rule of the
        # operands as well (#1522)
        operand = 'ptr'
        vk = 'val'

    top(g, 'func vcname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    top(g, 'func vcflag() -> Bool {\n    return true\n}')
    if src == 'list':
        decl, of = 'var {R}: [VCItem] = [VCItem(1), VCItem(2)]', '{R}'
        changes = {'grow': 'for k in range(64) {\n    {R}.push(VCItem(k))\n}',
                   'clear': '{R}.clear()', 'replace': '{R} = [VCItem(7)]'}
        inplace = '{R}[0].note = vcname(9)'
        holders = ''
    elif src == 'field':
        decl, of = 'var {R}: VCBook = VCBook(1)', '{R}.rows'
        changes = {'grow': 'for k in range(64) {\n    {R}.rows.push(VCItem(k))\n}',
                   'replace': '{R}.rows = [VCItem(7)]', 'around': '{R} = VCBook(5)'}
        inplace = '{R}.rows[0].note = vcname(9)'
        holders = ('object VCBook {\n    var rows: [VCItem]\n    init(i: Int) {\n'
                   '        self.rows = [VCItem(i), VCItem(i + 1)]\n    }\n}')
    else:
        decl, of = 'var {R}: [VCRow] = [VCRow(1), VCRow(4)]', '{R}[0].items'
        changes = {'grow': 'for k in range(64) {\n    {R}[0].items.push(VCItem(k))\n}',
                   'outer_clear': '{R}.clear()', 'replace': '{R} = [VCRow(9)]'}
        inplace = '{R}[0].items[0].note = vcname(9)'
        holders = ('object VCRow {\n    var items: [VCItem]\n    init(i: Int) {\n'
                   '        self.items = [VCItem(i), VCItem(i + 1)]\n    }\n}')
    change = g.pick(*sorted(changes))
    what = inplace if near == 'inplace' else changes[change]
    work = what.replace('{R}', 'vctwin' if near == 'other' else 'vcsrc')

    # what the callee runs before it reads what it was given, its extra
    # parameter and the argument for it
    xtype, xarg = None, None
    if near == 'after':
        run = 'val n = vcflag()\nprintln("{n}")'
    elif via == 'callee':
        run = work
    elif via == 'callee2':
        run = 'vcwork()'
    elif via == 'iface':
        run = 'vcstep.run()'
    else:
        run, xtype = 'f()', 'func() -> Void'
        xarg = 'vcwork' if via == 'given' else 'func() {\n    vcwork()\n}'
    xp = f'f: {xtype}' if xtype else ''

    method = ''
    if operand == 'receiver':
        method = (f'    func poke({xp}) {{\n        {ind(run, 2)}\n        self.note = vcname(5)\n'
                  '        println(self.tag.upper())\n    }\n')
    # (The functions below name the lists, and the callee names them.)
    late = []
    late.append('func vcwork() {\n    ' + ind(work) + '\n}')
    if via == 'iface' and near != 'after':
        late.append('interface VCStep {\n    func run() -> Void\n}\n'
                    'object VCSwap impl VCStep {\n    var n: Int\n    init() {\n        self.n = 1\n'
                    '    }\n    func run() -> Void {\n        self.n += 1\n        vcwork()\n    }\n}')
        late.append('var vcstep: VCStep = VCSwap()')
    top(g, 'object VCItem {\n    var tag: String\n    var note: String\n    init(i: Int) {\n'
           '        self.tag = vcname(i)\n        self.note = vcname(i + 10)\n    }\n' + method + '}')
    if holders:
        top(g, holders)
    top(g, decl.replace('{R}', 'vcsrc'))
    top(g, decl.replace('{R}', 'vctwin'))
    for text in late:
        top(g, text)
    more = (', ' + xp) if xp else ''
    if operand == 'ptr':
        top(g, f'func vcuse(p: *VCItem{more}) {{\n    {ind(run)}\n    println(p.tag.upper())\n}}')
        call = 'vcuse({E}{A})'
    elif operand == 'ptr_field':
        top(g, f'func vcuse(p: *String{more}) {{\n    {ind(run)}\n    println(p.upper())\n}}')
        call = 'vcuse({E}.tag{A})'
    elif operand == 'var_param':
        top(g, f'func vcuse(var p: VCItem{more}) {{\n    {ind(run)}\n    p.note = vcname(5)\n'
               '    println(p.tag.upper())\n}')
        call = 'vcuse({E}{A})'
    else:
        call = '{E}.poke({A})'

    def the_call(v, arg):
        a = '' if arg is None else (arg if operand == 'receiver' else ', ' + arg)
        return call.replace('{E}', v + '[0]').replace('{A}', a)

    view = 'view_mut' if writes else 'view'
    vt = 'ViewMut[VCItem]' if writes else 'View[VCItem]'
    take = of.replace('{R}', 'vcsrc') + f'.{view}()'
    twin = of.replace('{R}', 'vctwin') + f'.{view}()'
    g.tag('viewcall', src, operand, vk, via, change, near or 'breaks')
    b = Body()
    if vk == 'param':
        # the function that is given the view hands on the function it was
        # given
        top(g, f'func vcwalk(v: {vt}{more}) {{\n    '
               + ind(the_call('v', 'f' if xtype else None)) + '\n}')
        b.line(f'vcwalk({take}' + (', ' + xarg if xtype else '') + ')')
    elif vk == 'lambda':
        top(g, f'func vcgive(g: func({vt}) -> Void) {{\n    g({take})\n}}')
        b.line(f'vcgive(func(v: {vt}) {{\n    ' + ind(the_call('v', xarg)) + '\n})')
    else:
        if vk == 'val':
            b.line(f'val vw = {take}')
        elif vk == 'slice':
            b.line(f'val vw = {take}.slice(0, 1)')
        elif vk == 'var':
            b.line(f'var vw = {take}')
        else:
            b.line(f'var vw = {twin}')
            b.open('if vcflag()')
            b.line(f'vw = {take}')
            b.close()
        b.line(the_call('vw', xarg))
    if near == 'after':
        b.line('vcwork()')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.stale_only = src == 'list' and change == 'clear' and not g.safe
    return b


def area_viewnames(g):
    """A view that has no one list to name it by (#2427), in one of three
    uses: a view of a part of its element is read after a function gave
    the element another value (`live`), a `loop` over it runs a function
    that changes the list, a function `write`s through it under a loop
    over the list. The rules name a view by one list; a `var` view that is given
    another view, the value of a `match`, a copy of a view parameter were
    named by none, and nothing was held.

    `src` is what the view is of: `list` (a global list of objects),
    `field` (a list in a global object), `inner` (a list in an element of a
    global list). `vk` is how the view comes to have no one name: a `var`
    that is `assigned`, assigned on a `branch`, the value of a `match`, such
    a `var` given a `slice` of itself, a `val` copy of it (`valof`), a `var` copy of
    a view parameter that is sliced again (`param`), a `var` view
    parameter the function assigns (`self`), a `var` given to a callee
    that assigns it (`pick`), a `var` assigned the result of a function
    that returns a view of the list it is given (`result`). `via` is who
    makes the change: a function (`callee`), a function it calls
    (`callee2`), a method called through an interface (`iface`).
    `change`: the element is given another value (`assign`), the list is
    `clear`ed or `replace`d.

    `g.expect`: `checker` for a break, which a default build accepts, the
    checker rejects (E0377) and which reads freed memory when it runs
    (PF_BORROW_MEMCHECK); `safe` for a near miss, accepted in every mode
    and clean: `other` (a third list is changed), `last` (the
    view is given a view of the twin after the one of the source, and
    before the part is taken), `after` (the change is made when the part
    was read)."""
    g.family = 'elemwrite'
    src = g.pick('list', 'list', 'field', 'inner')
    vk = g.pick('assigned', 'branch', 'match', 'slice', 'valof', 'param', 'self', 'pick', 'result')
    via = g.pick('callee', 'callee', 'callee2', 'iface')
    near = g.pick(None, None, None, None, 'other', 'last', 'after')
    use_kind = g.pick('live', 'loop', 'loop', 'write', 'write')
    if use_kind == 'write' and vk in ('self', 'pick', 'result'):
        use_kind = 'loop'
    writes = use_kind == 'write'
    if near == 'last' and vk in ('match', 'param'):
        near = 'other'
    if near == 'after' and vk == 'self':
        # the caller's variable holds the view when the function returns
        near = 'other'

    top(g, 'func vnname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    top(g, 'func vnflag() -> Bool {\n    return true\n}')
    top(g, 'func vncount() -> Int {\n    return 2\n}')
    top(g, 'object VNItem {\n    var tag: String\n    var note: String\n    init(i: Int) {\n'
           '        self.tag = vnname(i)\n        self.note = vnname(i + 10)\n    }\n}')
    if src == 'list':
        decl, of = 'var {R}: [VNItem] = [VNItem(1), VNItem(2)]', '{R}'
        changes = {'assign': '{R}[0] = VNItem(7)', 'clear': '{R}.clear()',
                   'replace': '{R} = [VNItem(7)]'}
    elif src == 'field':
        decl, of = 'var {R}: VNBook = VNBook(1)', '{R}.rows'
        changes = {'assign': '{R}.rows[0] = VNItem(7)', 'clear': '{R}.rows.clear()',
                   'replace': '{R}.rows = [VNItem(7)]'}
        top(g, 'object VNBook {\n    var rows: [VNItem]\n    init(i: Int) {\n'
               '        self.rows = [VNItem(i), VNItem(i + 1)]\n    }\n}')
    else:
        decl, of = 'var {R}: [VNRow] = [VNRow(1), VNRow(4)]', '{R}[0].items'
        changes = {'assign': '{R}[0].items[0] = VNItem(7)', 'clear': '{R}[0].items.clear()',
                   'replace': '{R}[0] = VNRow(9)'}
        top(g, 'object VNRow {\n    var items: [VNItem]\n    init(i: Int) {\n'
               '        self.items = [VNItem(i), VNItem(i + 1)]\n    }\n}')
    change = g.pick(*sorted(changes))
    work = changes[change].replace('{R}', 'vnthird' if near == 'other' else 'vnsrc')
    if writes:
        # the change is a write through the view, by a function that is
        # given it, under a loop over the list
        change = 'through'
        top(g, 'func vnset(m: ViewMut[VNItem]) {\n    m[0] = VNItem(5)\n}')
    top(g, decl.replace('{R}', 'vnsrc'))
    top(g, decl.replace('{R}', 'vntwin'))
    top(g, decl.replace('{R}', 'vnthird'))
    top(g, 'func vnwork() {\n    ' + ind(work) + '\n}')
    if via == 'callee':
        run = 'vnwork()'
    elif via == 'callee2':
        top(g, 'func vnwork2() {\n    vnwork()\n}')
        run = 'vnwork2()'
    else:
        top(g, 'interface VNStep {\n    func run() -> Void\n}\n'
               'object VNSwap impl VNStep {\n    var n: Int\n    init() {\n        self.n = 1\n'
               '    }\n    func run() -> Void {\n        self.n += 1\n        vnwork()\n    }\n}')
        top(g, 'var vnstep: VNStep = VNSwap()')
        run = 'vnstep.run()'

    vt = 'ViewMut[VNItem]' if writes else 'View[VNItem]'
    view = 'view_mut' if writes else 'view'
    take = of.replace('{R}', 'vnsrc') + f'.{view}()'
    twin = of.replace('{R}', 'vntwin') + f'.{view}()'
    g.tag('viewnames', use_kind, src, vk, via, change, near or 'breaks')

    def use(b, v):
        if use_kind == 'write':
            over = of.replace('{R}', 'vnthird' if near == 'other' else 'vnsrc')
            b.open(f'for it in {over}')
            if near != 'after':
                b.line(f'vnset({v})')
            b.line('println(it.tag.upper())')
            b.close()
            if near == 'after':
                b.line(f'vnset({v})')
        elif use_kind == 'loop':
            b.open(f'for it in {v}')
            if near != 'after':
                b.line(run)
            b.line('println(it.tag.upper())')
            b.close()
            if near == 'after':
                b.line(run)
        else:
            b.line(f'val part = {v}[0].tag.bytes()')
            if near == 'after':
                b.line('println("{part[0]}")')
                b.line(run)
            else:
                b.line(run)
                b.line('println("{part[0]}")')

    b = Body()
    if vk in ('param', 'self'):
        # the use is in a function that is given the view, or the list
        f = Body()
        if vk == 'param':
            f.line('var vw = p')
            f.line('vw = vw.slice(0, 1)')
            head = f'func vnwalk(p: {vt})'
            call = f'vnwalk({take})'
        else:
            lt = {'list': '[VNItem]', 'field': '[VNItem]', 'inner': '[VNItem]'}[src]
            f.line('vw = l.view()')
            if near == 'last':
                f.line('vw = m.view()')
            head = f'func vnwalk(var vw: {vt}, var l: {lt}, var m: {lt})'
            b.line('var spare: [VNItem] = [VNItem(3)]')
            b.line('var first = spare.view()')
            call = ('vnwalk(first, ' + of.replace('{R}', 'vnsrc') + ', '
                    + of.replace('{R}', 'vntwin') + ')')
        use(f, 'vw')
        top(g, head + ' {\n' + '\n'.join(f.lines) + '\n}')
        b.line(call)
    else:
        v = 'vw'
        if vk == 'match':
            b.line(f'val vw = match vncount() {{\n    2 -> {take}\n    else -> {twin}\n}}')
        elif vk == 'pick':
            top(g, f'func vnpick(var o: {vt}, l: [VNItem]) {{\n    o = l.view()\n}}')
            b.line(f'var vw = {twin}')
            b.line('vnpick(vw, ' + of.replace('{R}', 'vnsrc') + ')')
        elif vk == 'result':
            top(g, f'func vnhead(l: [VNItem]) -> {vt} {{\n    return l.view()\n}}')
            b.line('var vw = vnhead(' + of.replace('{R}', 'vntwin') + ')')
            b.line('vw = vnhead(' + of.replace('{R}', 'vnsrc') + ')')
        elif vk == 'assigned':
            b.line(f'var vw = {twin}')
            b.line(f'vw = {take}')
        else:
            b.line(f'var vw = {twin}')
            b.open('if vnflag()')
            b.line(f'vw = {take}')
            b.close()
        if near == 'last':
            b.line(f'vw = {twin}')
        if vk == 'slice':
            b.line('vw = vw.slice(0, 1)')
        elif vk == 'valof':
            b.line('val vv = vw.slice(0, 1)')
            v = 'vv'
        use(b, v)
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    # A view of a part reads freed memory. Under a loop the variable is
    # kept for the round or the run stops at a pin: a default build is not
    # held to a read of freed memory there.
    g.stale_only = use_kind != 'live' and not g.safe
    return b


OLD = {'life': 5, 'iter': 3, 'consume': 2, 'pinned': 1}
# Areas drawn only when PF_BORROW_AREAS names them, so that the programs of
# the seeds above stay what they were (the test `prog_fuzz_borrow_operands`).
OWN = {'operand': area_operand, 'chanlocal': area_chanlocal, 'chanreach': area_chanreach,
       'wide': area_wide, 'blocks': area_blocks, 'clash': area_clash, 'values': area_values,
       'elempath': area_elempath, 'hcopy': area_hcopy, 'matchview': area_matchview,
       'matchheld': area_matchheld, 'matchmoved': area_matchmoved, 'typeview': area_typeview, 'ifaceheld': area_ifaceheld,
       'typeptr': area_typeptr, 'typefor': area_typefor, 'typeearly': area_typeearly, 'carried': area_carried,
       'elemwrite': area_elemwrite, 'elemview': area_elemview, 'operandlent': area_operandlent,
       'operandfn': area_operandfn,
       'ifaceowned': area_ifaceowned, 'forkept': area_forkept, 'ifaceelem': area_ifaceelem}
OWN['partsheld'] = area_partsheld
OWN['elemconst'] = area_elemconst
OWN['matchslice'] = area_matchslice
OWN['boxheld'] = area_boxheld
OWN['boxbehind'] = area_boxbehind
OWN['handlerecv'] = area_handlerecv
OWN['elemroute'] = area_elemroute
OWN['elemunpinned'] = area_elemunpinned
OWN['lentresult'] = area_lentresult
OWN['paramcheck'] = area_paramcheck
OWN['ifacepay'] = area_ifacepay
OWN['viewread'] = area_viewread
OWN['builder'] = area_builder
OWN['viewroute'] = area_viewroute
OWN['viewhandle'] = area_viewhandle
OWN['viewlater'] = area_viewlater
OWN['viewgiven'] = area_viewgiven
OWN['viewfn'] = area_viewfn
OWN['viewgivenfn'] = area_viewgivenfn
OWN['viewbeside'] = area_viewbeside
OWN['viewplaces'] = area_viewplaces
OWN['viewlambdarun'] = area_viewlambdarun
OWN['viewclosure'] = area_viewclosure
OWN['viewunnamed'] = area_viewunnamed
def area_viewlent(g):
    """A value lent out of an element of a view parameter while the
    function that lends it makes a change (#2734). The rule of the
    operands in use names a place by its list; the list of a view
    parameter is the caller's, so the function says to its callers what it
    holds while it makes which change and the call that gives the view
    compares the two.

    `value` is what is held: an interface value of the element (`iface`),
    a list of it (`list`), the element (`elem`), each lent by value to a
    call, and a String read for a call while a later operand makes the
    change (`later`). `route` is how the function comes by its view: a
    `param`, one `handed` on, a `var` copy of it (`varcopy`), a `method`,
    a function `bound` to a `val`, a function `given` by name to one that
    calls it with the view it is given, the view parameter of a lambda
    that is given the view (`lambda`) or called with it (`lambdaval`).
    `via` is who makes the change: the `callee`, a function it calls
    (`callee2`), a method called through an interface (`iface`), a
    function the callee is `given`, an assignment through a second view
    parameter (`viewmut`); the last two where the route can carry a second
    argument. `change`: the element is `replace`d, the `part` that is
    lent is, the list is `clear`ed.

    `g.expect`: `checker` for a break, which a default build accepts and
    the checker rejects (E0377). An interface value that is lent is held
    for the call (#2999): the run reads no freed memory
    (PF_BORROW_MEMCHECK) and prints the value that was lent
    (`g.held_out`). The other values are kept or pinned by the generated
    code and the run is not asked for (`g.stale_only`). `safe` for a near
    miss, accepted in every mode and clean: a view of the twin of the list
    (`other`), the twin changed (`twin`), a view of a local list
    (`local`)."""
    g.family = 'elemwrite'
    value = g.pick('iface', 'iface', 'list', 'elem', 'later')
    route = g.pick('param', 'param', 'handed', 'varcopy', 'method', 'bound', 'given', 'lambda',
                   'lambdaval')
    via = g.pick('callee', 'callee', 'callee2', 'iface', 'given', 'viewmut')
    change = g.pick('replace', 'replace', 'part', 'clear')
    near = g.pick(None, None, None, None, 'other', 'twin', 'local')
    carries = route in ('param', 'handed', 'varcopy', 'method')
    if via in ('given', 'viewmut') and not carries:
        route = g.pick('param', 'handed', 'varcopy', 'method')
    if via == 'viewmut':
        # through a view an element is assigned: nothing else
        change = 'replace'
    if near == 'local' and via == 'viewmut':
        near = 'other'

    top(g, 'func vlname(i: Int) -> String {\n'
           '    return "name number {i} long enough for the heap"\n}')
    top(g, 'interface VLShape {\n    readonly func label() -> String\n}')
    top(g, 'object VLCircle impl VLShape {\n    val tag: String\n'
           '    readonly func label() -> String {\n        return self.tag\n    }\n}')
    top(g, 'object VLItem {\n    var shape: VLShape\n    var note: String\n    var items: [String]\n'
           '    init(i: Int) {\n        self.shape = VLCircle(vlname(i))\n'
           '        self.note = vlname(i + 10)\n        self.items = [vlname(i + 20), vlname(i + 30)]\n'
           '    }\n}')
    top(g, 'var vlsrc: [VLItem] = [VLItem(1), VLItem(2)]')
    top(g, 'var vltwin: [VLItem] = [VLItem(3), VLItem(4)]')
    part = {'iface': 'shape = VLCircle(vlname(4))', 'list': 'items = [vlname(5)]',
            'elem': 'note = vlname(6)', 'later': 'note = vlname(6)'}[value]
    changes = {'replace': '{R}[0] = VLItem(77)', 'part': '{R}[0].' + part, 'clear': '{R}.clear()'}
    work = changes[change].replace('{R}', 'vltwin' if near == 'twin' else 'vlsrc')
    top(g, 'func vlwork() {\n    ' + work + '\n}')
    xtype, xarg = None, None
    if via == 'callee':
        run = work
    elif via == 'callee2':
        run = 'vlwork()'
    elif via == 'iface':
        top(g, 'interface VLStep {\n    func run() -> Void\n}\n'
               'object VLSwap impl VLStep {\n    var n: Int\n    init() {\n        self.n = 1\n'
               '    }\n    func run() -> Void {\n        self.n += 1\n        vlwork()\n    }\n}')
        top(g, 'var vlstep: VLStep = VLSwap()')
        run = 'vlstep.run()'
    elif via == 'given':
        run, xtype = 'x()', 'func() -> Void'
        xarg = g.pick('vlwork', 'func() {\n    vlwork()\n}')
    else:
        run, xtype = 'x[0] = VLItem(77)', 'ViewMut[VLItem]'
        xarg = ('vltwin' if near == 'twin' else 'vlsrc') + '.view_mut()'
    more = f', x: {xtype}' if xtype else ''
    if value == 'iface':
        top(g, f'func vluse(s: VLShape{more}) {{\n    {ind(run)}\n    println(s.label().upper())\n}}')
        call = 'vluse({E}.shape{A})'
    elif value == 'list':
        top(g, f'func vluse(l: [String]{more}) {{\n    {ind(run)}\n    println(l[0].upper())\n}}')
        call = 'vluse({E}.items{A})'
    elif value == 'elem':
        top(g, f'func vluse(h: VLItem{more}) {{\n    {ind(run)}\n'
               '    println(h.shape.label().upper())\n}')
        call = 'vluse({E}{A})'
    else:
        top(g, 'func vllater(' + (f'x: {xtype}' if xtype else '') + ') -> String {\n    '
               + ind(run) + '\n    return vlname(8)\n}')
        top(g, 'func vlshow(s: String, t: String) {\n    println("{s} {t}")\n}')
        call = 'vlshow({E}.note, vllater({A0}))'

    def the_call(v, arg):
        got = call.replace('{E}', v + '[0]')
        return got.replace('{A0}', arg or '').replace('{A}', ', ' + arg if arg else '')

    inner = the_call('v', 'x' if xtype else None)
    vt = 'View[VLItem]'
    walk = f'func vlwalk(v: {vt}{more}) {{\n    {ind(inner)}\n}}'
    apply = f'func vlapply(g: func({vt}) -> Void, v: {vt}) {{\n    g(v)\n}}'
    g.tag('viewlent', value, route, via, change, near or 'breaks')
    b = Body()
    if near == 'local':
        b.line('val vllocal = [VLItem(7), VLItem(8)]')
    of = {'other': 'vltwin', 'local': 'vllocal'}.get(near, 'vlsrc')
    take = of + '.view()'
    extra = (', ' + xarg) if xtype else ''
    if route == 'param':
        top(g, walk)
        b.line(f'vlwalk({take}{extra})')
    elif route == 'handed':
        top(g, walk)
        top(g, f'func vlouter(v: {vt}{more}) {{\n    vlwalk(v.slice(0, 2)' + (', x' if xtype else '')
               + ')\n}')
        b.line(f'vlouter({take}{extra})')
    elif route == 'varcopy':
        top(g, f'func vlwalk(p: {vt}{more}) {{\n    var v = p\n    v = v.slice(0, 2)\n    '
               + ind(inner) + '\n}')
        b.line(f'vlwalk({take}{extra})')
    elif route == 'method':
        top(g, 'object VLWalker {\n    val k: Int\n' + f'    func walk(v: {vt}{more}) {{\n        '
               + ind(inner, 2) + '\n    }\n}')
        b.line('var vlw = VLWalker(1)')
        b.line(f'vlw.walk({take}{extra})')
    elif route == 'bound':
        top(g, walk)
        b.line('val vlf = vlwalk')
        b.line(f'vlf({take})')
    elif route == 'given':
        top(g, walk)
        top(g, apply)
        b.line(f'vlapply(vlwalk, {take})')
    elif route == 'lambda':
        top(g, apply)
        top(g, f'func vlouter(w: {vt}) {{\n    vlapply(func(v: {vt}) {{\n        ' + ind(inner, 2)
               + '\n    }, w)\n}')
        b.line(f'vlouter({take})')
    else:
        top(g, f'func vlouter(w: {vt}) {{\n    val l = func(v: {vt}) {{\n        ' + ind(inner, 2)
               + '\n    }\n    l(w)\n}')
        b.line(f'vlouter({take})')
    b.line('println("done")')
    g.safe = near is not None
    g.must = False
    g.expect = 'safe' if g.safe else 'checker'
    g.view_loop = False
    g.stale_only = not g.safe and value != 'iface'
    if not g.safe and value == 'iface':
        g.held_out = 'NAME NUMBER 1 LONG ENOUGH FOR THE HEAP\ndone\nend\n'
    return b


OWN['viewwrite'] = area_viewwrite
OWN['viewlent'] = area_viewlent
OWN['viewtask'] = area_viewtask
OWN['undermethod'] = area_undermethod
OWN['viewenum'] = area_viewenum
OWN['viewlambda'] = area_viewlambda
OWN['viewelem'] = area_viewelem
OWN['viewblock'] = area_viewblock
OWN['viewcall'] = area_viewcall
OWN['viewparam'] = area_viewparam
OWN['fixedview'] = area_fixedview
OWN['viewnames'] = area_viewnames
OWN['vieworigin'] = area_vieworigin
OWN['viewrepoint'] = area_viewrepoint
OWN['viewglobal'] = area_viewglobal


def area_paths(g):
    """A condition that is tested more than once (#3339): a pointer is
    carried into a holder, its storage ends and the holder is read, each
    under a test of the same `val`, comparison or loop variable, of its
    negation, of another one, or under none. A condition over a `var` that
    is assigned on the way selects nothing. The reference model runs each
    path by itself, so with one condition the verdict must be exact."""
    g.family = 'life'
    b = Body()
    turns = g.chance(0.35)
    two = g.chance(0.4)
    names = ['go'] + (['other'] if two else [])
    h = g.pick('q', 'hub_f', 'hub_m', 'box', 'box', 'list')
    storage = g.pick('block', 'heap', 'arena')
    g.tag('paths', storage, h, 'turns' if turns else 'once', 'two' if two else 'one')
    outside = g.chance(0.5) if turns else True   # the conditions are the function's
    changes = g.chance(0.15)        # a condition over a `var` that is assigned
    changing = [None]
    if changes:
        g.tag('changes')

    def conditions():
        for n in names:
            form = g.pick('call', 'compare', 'compare')
            if form == 'call' or n == 'other':
                b.line(f'{"var" if changes and n == "go" else "val"} {n} = cond({g.k()}{" + i" if turns and not outside else ""})')
                tests[n] = n
            elif turns and not outside:
                changing.clear()
                tests[n] = f'i {g.pick("==", "<")} {g.pick(1, 2)}'
            else:
                b.line(f'{"var" if changes else "val"} n = {g.k()}')
                tests[n] = f'n < {g.k()}'
        if changes and changing:
            changing[0] = 'go = not go' if tests['go'] == 'go' else f'n = {g.k()}'

    def test(name=None):
        t = tests[name or g.pick(*names)]
        kind = g.pick('is', 'not', 'not')
        if two and g.chance(0.2):
            t = f'{tests["go"]} and {tests["other"]}'
        if kind == 'is':
            return t
        return f'not ({t})' if ' ' in t else f'not {t}'

    def under(p, write):
        if not g.chance(p):
            write()
            return
        t = test()
        b.open(f'if {t}')
        write()
        if g.chance(0.15):
            b.close(' else {')
            b.depth += 1
            b.line('println("other way")')
        b.close()

    def read():
        g.use(b, h, 'here')

    tests = {}
    if outside:
        conditions()
    g.holder_decl(b, h)
    b.line(f'val live = Cell({g.rng.randrange(100, 199)})')
    under(0.3 if outside else 0.0, lambda: g.store(b, h, 'live'))
    if turns:
        b.open(f'for i in range({g.pick(2, 3)})')
        if not outside:
            conditions()
        if g.chance(0.5):
            under(0.9, read)
    if storage == 'block':
        b.open('')
        b.line(f'val c = Cell({g.rng.randrange(1, 99)})')
    elif storage == 'heap':
        b.line(f'val c = heap Cell({g.rng.randrange(1, 99)})')
    else:
        b.line('val a = Arena(4096)')
        b.line(f'val c = heap(in: a) Cell({g.rng.randrange(1, 99)})')
    under(0.85, lambda: g.store(b, h, 'c'))
    if storage == 'block':
        b.close()
    elif storage == 'heap':
        under(0.4, lambda: b.line('free c'))
    else:
        under(0.4, lambda: b.line('a.reset()'))
    if changes and changing:
        b.line(changing[0])
    if g.chance(0.25):
        under(0.8, lambda: g.store(b, h, 'live'))
    for _ in range(g.pick(1, 1, 2)):
        under(0.9, read)
    if turns:
        b.close()
        if g.chance(0.3):
            under(0.8 if outside else 0.0, read)
    return b


OWN['paths'] = area_paths


def area_freepaths(g):
    """An object that is released, used and given a new value, each under a
    test of a condition, of its negation or under none (#3386): rule B2
    follows the conditions of a path as B1 does (area_paths). The object is
    made in the turn of the loop or before it, and so is the condition. The
    release may be deferred. A condition over a `var` that is assigned on
    the way selects nothing."""
    g.family = 'life'
    b = Body()
    turns = g.chance(0.4)
    two = g.chance(0.3)
    changes = g.chance(0.15)
    inside = turns and g.chance(0.6)      # the condition is declared by the turn
    made_inside = turns and g.chance(0.85)
    g.tag('freepaths', 'turns' if turns else 'once', 'two' if two else 'one')
    tests = []
    last = [None]     # the test the last release was under

    def negated(t):
        if t.startswith('not '):
            return t[5:-1] if t[4] == '(' else t[4:]
        return f'not ({t})' if ' ' in t else f'not {t}'

    def conditions():
        kind = 'var' if changes else 'val'
        form = g.pick('call', 'compare', 'turn' if inside else 'compare')
        if form == 'call':
            b.line(f'{kind} go = cond({g.k()}{" + i" if inside else ""})')
            tests.append('go')
        elif form == 'turn':
            tests.append(f'i {g.pick("==", "<")} {g.pick(1, 2)}')
        else:
            b.line(f'{kind} n = {g.k()}')
            tests.append(f'n < {g.k()}')
        if two:
            b.line(f'val other = cond({g.k()})')
            tests.append('other')

    def test():
        if last[0] and g.chance(0.8):
            return negated(last[0])
        t = g.rng.choice(tests)
        if two and g.chance(0.25):
            t = f'{tests[0]} {g.pick("and", "or")} other'
        return t if g.chance(0.5) else negated(t)

    def under(p, *lines):
        if not g.chance(p):
            for text in lines:
                b.line(text)
            return
        t = test()
        if 'free c' in lines:
            last[0] = t
        b.open(f'if {t}')
        for text in lines:
            b.line(text)
        if g.chance(0.1):
            b.close(' else {')
            b.depth += 1
            b.line(g.pick('println("other way")', 'println("{c.v}")', 'free c'))
        b.close()

    def make():
        b.line(f'var c = heap Cell({g.rng.randrange(1, 99)})')

    if not inside:
        conditions()
    if not made_inside:
        make()
    if turns:
        b.open(f'for i in range({g.pick(2, 3)})')
        if inside:
            conditions()
        if made_inside:
            make()
    for step in range(g.pick(2, 2, 2, 3, 4)):
        what = 'free' if step == 0 else g.pick('free', 'use', 'use', 'both', 'both', 'renew')
        if changes and step == 1 and tests[0][0] in 'gn':
            b.line('go = not go' if tests[0] == 'go' else f'n = {g.k()}')
        if what == 'both':
            under(0.98, 'println("{c.v}")', 'free c')
        elif what == 'renew':
            under(0.97, 'free c', f'c = heap Cell({g.rng.randrange(1, 99)})')
        else:
            under(0.97, 'free c' if what == 'free' else 'println("{c.v}")')
    if g.chance(0.25):
        b.line('defer println("end")')
        b.line(f'defer if {test()} {{ free c }}')
    if turns:
        b.close()
    return b


OWN['freepaths'] = area_freepaths


def area_condvars(g):
    """A program of `paths` or `freepaths` whose conditions are held by a
    `var` (#3387) that is given another value in some of them: between two
    tests, under a third one, by a closure or by a function it is lent to."""
    b = g.pick(area_paths, area_freepaths, area_freepaths)(g)
    g.tag('condvars')
    names = [m.group(1) for m in (re.match(r'^ *va[lr] (go|other|n) = ', x) for x in b.lines) if m]
    lines = [re.sub(r'^( *)val (go|other|n) = ', r'\1var \2 = ', x) for x in b.lines]
    if not names:
        b.lines = lines
        return b
    name = g.rng.choice(names)
    first = next(i for i, x in enumerate(lines) if re.match(rf'^ *var {name} = ', x))
    depth = len(lines[first]) - len(lines[first].lstrip())
    spots = []       # where a statement can stand in the block that declares it
    for i in range(first + 1, len(lines) + 1):
        d = len(lines[i]) - len(lines[i].lstrip()) if i < len(lines) else 0
        if i < len(lines) and d == depth and lines[i].strip()[0] != '}':
            spots.append(i)
        if d < depth or (d == depth and lines[i].strip() == '}' and depth > 4):
            break
    if spots and g.chance(0.5):
        value = g.k() if name == 'n' else g.pick(f'not {name}', f'cond({g.k()})')
        change = f'{name} = {value}'
        how = g.pick('plain', 'plain', 'plain', 'under', 'lent', 'closure')
        g.tag('changed', how)
        if how == 'under':
            change = f'if cond({g.k()}) {{ {change} }}'
        elif how == 'lent':
            kind = 'Int' if name == 'n' else 'Bool'
            top = f'func alter(var x: {kind}) {{ x = {"3" if name == "n" else "not x"} }}'
            if top not in g.tops:
                g.tops.append(top)
            change = f'alter({name})'
        elif how == 'closure':
            change = f'val alter = func() {{ {name} = {"3" if name == "n" else "not " + name} }}\nalter()'
        at = g.rng.choice(spots)
        lines[at:at] = [' ' * depth + x for x in change.split('\n')]
    b.lines = lines
    return b


OWN['condvars'] = area_condvars


OPPOSITE = {'==': '!=', '!=': '==', '<': '>=', '>=': '<', '>': '<=', '<=': '>'}
MIRRORED = {'==': '==', '!=': '!=', '<': '>', '>': '<', '<=': '>=', '>=': '<='}


def area_condforms(g):
    """A program of `paths` or `freepaths` whose tests are each written in
    another way that asks the same (#3387): `n >= 3` for `not (n < 3)`,
    `3 > n` for `n < 3`, `not x or not y` for `not (x and y)`."""
    b = g.pick(area_paths, area_freepaths)(g)
    g.tag('condforms')

    def atom(t, negated):
        m = re.match(r'^(\w+) (==|<) (\w+)$', t)
        if not m:
            return f'not {t}' if negated else t
        left, op, right = m.groups()
        wrapped = negated and g.chance(0.3)
        if negated and not wrapped:
            op = OPPOSITE[op]
        if g.chance(0.4):
            left, op, right = right, MIRRORED[op], left
        t = f'{left} {op} {right}'
        return f'not ({t})' if wrapped else t

    def form(t):
        negated = t.startswith('not ')
        if negated:
            t = t[4:]
            if t[0] == '(':
                t = t[1:-1]
        for word, dual in (('and', 'or'), ('or', 'and')):
            sides = t.split(f' {word} ')
            if len(sides) == 2:
                if negated and g.chance(0.6):
                    return f' {dual} '.join(atom(x, True) for x in sides)
                t = f' {word} '.join(atom(x, False) for x in sides)
                return f'not ({t})' if negated else t
        return atom(t, negated)

    b.lines = [re.sub(r'\bif (.*?) \{', lambda m: f'if {form(m.group(1))} {{', x) for x in b.lines]
    return b


OWN['condforms'] = area_condforms


def choose(g):
    """The area of this program: a function of g, or None for one of
    pf_borrow's own families. PF_BORROW_AREAS=a,b restricts the choice."""
    import os
    only = [a for a in os.environ.get('PF_BORROW_AREAS', '').split(',') if a]
    own = [a for a in only if a in OWN]
    if own:
        return OWN[g.rng.choice(own)]
    names = [a for a in list(OLD) + list(AREAS) if not only or a in only]
    w = [OLD.get(a) or WEIGHTS[a] for a in names]
    a = g.rng.choices(names, w)[0]
    if a in OLD:
        g.family = a
        return lambda g_: getattr(g_, a)()
    return AREAS[a]


def classify(g, ironc, d, name, build=None):
    """pf_borrow.classify on g's program, then settle(). A program that
    imports a library (raylib) is built by `ironc build`, which links it:
    the cached runtime does not."""
    import pf_borrow
    src = g.render()
    imports = getattr(g, 'imports', None)
    if imports:
        src = ''.join(f'import {m}\n' for m in imports) + '\n' + src
    if getattr(g, 'own_build', False):
        build = None
    import borrow_model
    res = pf_borrow.classify(ironc, d, name, src, safe=g.safe, build=build,
                             model=g.family in borrow_model.FAMILIES)
    if g.family == 'paramcheck':
        paramcheck_modes(g, ironc, d, name, res)
    return settle(g, res)


def settle_every_build(g, res):
    """A break the checker holds (`checker`) that is rejected without a flag
    by E0377 on a view (#2840: a view of a global, of a part of one or of a
    local that a closure shares, changed by code that is called). The
    program built with the rule waived (pf_borrow.classify, `waived`) must
    fail at run time, but where the generator knows it reads no freed memory
    (`stale_only`: the slots are zeroed) or the round keeps what the view
    reads (`kept`, `loop_stops`, `guard_stops`, `builder_stops`) or the call
    holds what it was lent (`held_out`)."""
    import os
    waived = res.get('waived')
    quiet = any(getattr(g, a, False) for a in ('stale_only', 'kept', 'loop_stops', 'guard_stops',
                                                 'builder_stops', 'held_out'))
    if getattr(g, 'safe', False):
        res['detail'] = f'a near miss that is rejected ({",".join(g.tags)}): {res.get("detail", "")}'
        res['status'] = 'over_reject'
    elif waived == 'cfail':
        res['detail'] = f'rejected on every build, and does not build with the rule waived ({",".join(g.tags)})'
        res['status'] = 'missed'
    elif waived == 'clean' and os.environ.get('PF_BORROW_MEMCHECK') and not quiet:
        res['detail'] = f'rejected on every build, and runs clean with the rule waived ({",".join(g.tags)}): {res.get("detail", "")}'
        res['status'] = 'over_reject'
    else:
        res['status'] = 'agree'


def settle(g, res):
    """The outcome after the generator's own knowledge: a definite violation
    no run-time check sees, and the listed gaps that reject correct code."""
    st = res['status']
    if g.family == 'operand':
        # nothing at run time sees a read of freed memory, and the near
        # misses are exact: an accepted break and a rejected near miss fail
        if getattr(g, 'must', False) and res.get('all_verified'):
            st = res['status'] = 'clean'
        elif g.safe and st == 'false_reject':
            res['status'] = 'over_reject'
    if g.family in ('wide', 'blocks', 'clash', 'values', 'elempath', 'elemconst',
                    'hcopy'):
        # the run-time checks see every break drawn and the near misses are
        # exact: a break that is not rejected and a near miss that is fail
        if g.safe and st == 'false_reject':
            res['status'] = 'over_reject'
        elif not g.safe and st in ('clean', 'reject_ran'):
            st = res['status'] = 'missed'
            res['detail'] = f'the program was built to abort and ran to its end ({",".join(g.tags)})'
    if g.family == 'handlerecv':
        # the same, and the stop of a value lent from the element is its
        # guard (#2390), which is no pin of the list: it is the stop the
        # break was built for, and the checker has to have rejected it
        if g.safe and st == 'false_reject':
            res['status'] = 'over_reject'
        elif not g.safe and (res.get('all_verified') or st in ('clean', 'reject_ran')):
            res['detail'] = f'a break was accepted, or ran to its end ({",".join(g.tags)}): {st}'
            st = res['status'] = 'missed'
        elif st == 'other_exit' and LENT_GUARD_STOP in str(res.get('detail', '')):
            st = res['status'] = 'agree'
    if g.family == 'elemwrite':
        # the breaks and the near misses are exact (area_elemwrite)
        import os
        want = getattr(g, 'expect', None)
        saw = st == 'missed' and str(res.get('detail', '')).startswith('valgrind')
        if want == 'safe':
            if st in ('rejected', 'false_reject', 'reject_ran'):
                res['detail'] = f'a near miss that is rejected ({",".join(g.tags)}): {res.get("detail", "")}'
                st = res['status'] = 'over_reject'
            elif st != 'clean':
                res['detail'] = f'a near miss that does not run clean ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
        elif want == 'always':
            # an error on every build: the check without a flag rejects it
            codes = ('E0377', 'E0370') if getattr(g, 'view_loop', False) else ('E0377',)
            if st != 'rejected' or res.get('code') not in codes:
                res['detail'] = f'an element changed in the body of the loop over its list and not rejected without a flag ({",".join(g.tags)}): {st}'
                st = res['status'] = 'missed'
        elif st == 'rejected' and res.get('waived'):
            # a view of a global, of a part of one or of a local that a
            # closure shares: E0377 on every build (#2840). Built with the
            # rule waived the break fails at run time, but where the slots
            # are zeroed (`stale_only`) or the round keeps what the view
            # reads (`kept`)
            settle_every_build(g, res)
            st = res['status']
        elif st == 'rejected':
            res['detail'] = f'a change made by a callee is rejected without a flag ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'over_reject'
        elif res.get('all_verified', True):
            if not saw:
                res['detail'] = f'an element changed under the loop over its list and no E0377 with the checker ({",".join(g.tags)}): {st}'
            st = res['status'] = 'missed'
        elif getattr(g, 'kept', False):
            # the loop variable is kept for the round: the run is clean, or,
            # for an element that owns a list (`obj`), stops at the pin when
            # the change frees or moves the buffer of that list
            stopped = 'obj' in g.tags and st in ('agree', 'site_verified') and \
                res.get('panic') is not None
            if saw or (st != 'reject_ran' and not stopped):
                res['detail'] = f'the loop variable is kept for the round and the run is not clean ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
            else:
                st = res['status'] = 'agree'
        elif getattr(g, 'held_out', None) is not None:
            # the value that is lent is held for the call (area_viewlent): a
            # run that reads freed memory, that stops or that prints another
            # value is a miss
            if saw or st != 'reject_ran' or res.get('out') != g.held_out:
                res['detail'] = f'a value lent to a call is not held for it ({",".join(g.tags)}): {st} {res.get("out", res.get("detail", ""))}'
                st = res['status'] = 'missed'
            else:
                st = res['status'] = 'agree'
        elif getattr(g, 'loop_stops', False):
            # the loop over a view of a growable list stops at its count
            # (area_viewread): a run that reads freed memory, or that ends
            # without the stop, is a miss
            if saw or 'list changed while' not in str(res.get('panic') or ''):
                res['detail'] = f'the loop over a view of a list did not stop before a read of freed memory ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
            else:
                st = res['status'] = 'agree'
        elif getattr(g, 'guard_stops', False):
            # the round guards the element (area_builder): a run that reads
            # freed memory, or that ends without the stop, is a miss
            stopped = 'an element that a for loop is reading' in str(res.get('panic') or '')
            if getattr(g, 'guard_or_lent', False) and st == 'other_exit':
                stopped = stopped or any(t in str(res.get('detail', ''))
                                         for t in (LENT_GUARD_STOP, LENT_CHANGE_STOP))
            if saw or not stopped:
                res['detail'] = f'the guard of the round did not stop the program before a read of freed memory ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
            else:
                st = res['status'] = 'agree'
        elif st == 'other_exit' and LENT_GUARD_STOP in str(res.get('detail', '')):
            # the break is real and the run does not reach it: the value
            # that is lent holds a part nothing keeps (a StringBuilder is a
            # `nocopy` object), its bytes are guarded for the call, and
            # replacing the part there stops the program (#2390)
            st = res['status'] = 'agree'
        elif st == 'other_exit' and LENT_CHANGE_STOP in str(res.get('detail', '')):
            # the same value is lent as the bytes it had at the call
            # (#2420), and the push to the builder where it lies stops the
            # program before its buffer moves
            st = res['status'] = 'agree'
        elif st == 'other_exit' and VIEW_PIN_STOP in str(res.get('detail', '')):
            # the view is pinned over the change, which stops the program
            # before the freed memory is read
            st = res['status'] = 'agree'
        elif getattr(g, 'builder_stops', False):
            # the round pins the buffer of the builder (area_builder): a run
            # that reads freed memory, or that ends without the stop, is a
            # miss
            if saw or 'StringBuilder changed while a for loop is reading' not in str(res.get('panic') or ''):
                res['detail'] = f'the pin of the builder did not stop the program before a read of freed memory ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
            else:
                st = res['status'] = 'agree'
        elif os.environ.get('PF_BORROW_MEMCHECK') and not saw and not getattr(g, 'stale_only', False):
            res['detail'] = f'built to read freed memory, and valgrind saw none ({",".join(g.tags)}): {st}'
            st = res['status'] = 'over_reject'
        else:
            st = res['status'] = 'agree'
    if g.family in ('viewwrite', 'viewenum', 'viewlambda', 'viewblock', 'viewparam', 'viewtask'):
        # the breaks and the near misses are exact (area_viewwrite, area_viewenum,
        # area_viewlambda, area_viewblock, area_viewparam, area_viewtask): a break
        # is an error of every build, a near miss is accepted in every mode
        # and runs clean
        if g.expect == 'safe':
            if st in ('rejected', 'false_reject', 'reject_ran'):
                res['detail'] = f'a near miss that is rejected ({",".join(g.tags)}): {res.get("detail", "")}'
                st = res['status'] = 'over_reject'
            elif st != 'clean':
                res['detail'] = f'a near miss that does not run clean ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
        elif st != 'rejected' or res.get('code') != g.code:
            what = {'viewenum': 'a view kept in an enum',
                    'viewlambda': 'a lambda that breaks the view rules of a signature',
                    'viewblock': 'a view read after the block of its source ended',
                    'viewparam': 'the source of a view of a parameter, changed during the call,',
                    'viewtask': 'a change made by a task under a view'}.get(
                        g.family, 'a write through a view')
            res['detail'] = f'{what} that is not {g.code} without a flag ({",".join(g.tags)}): {st} {res.get("code")} {str(res.get("detail", ""))[:80]}'
            st = res['status'] = 'missed'
    if g.family == 'viewglobal':
        # the breaks and the near misses are exact (area_viewglobal): an
        # error of every build, or E0377 with the checker and a run that
        # reads freed memory or stops; a near miss is accepted in every
        # mode and runs clean
        saw = st == 'missed' and str(res.get('detail', '')).startswith('valgrind')
        if g.expect == 'safe':
            if st in ('rejected', 'false_reject', 'reject_ran'):
                res['detail'] = f'a near miss that is rejected ({",".join(g.tags)}): {res.get("detail", "")}'
                st = res['status'] = 'over_reject'
            elif st != 'clean':
                res['detail'] = f'a near miss that does not run clean ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
        elif g.expect == 'always':
            if st != 'rejected' or res.get('code') != g.code:
                res['detail'] = f'a view rule of every build in a global initializer that is not {g.code} without a flag ({",".join(g.tags)}): {st} {res.get("code")} {str(res.get("detail", ""))[:80]}'
                st = res['status'] = 'missed'
        elif st == 'rejected' and res.get('waived'):
            # a view of the global read after a call changed it: E0377 on
            # every build (#2840), and a failure at run time when the rule
            # is waived
            settle_every_build(g, res)
            st = res['status']
        elif st == 'rejected':
            res['detail'] = f'a change made by a callee is rejected without a flag ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'over_reject'
        elif res.get('all_verified', True) or 'B3' not in (res.get('rules') or []):
            if not saw:
                res['detail'] = f'a view or a loop of a global initializer and no E0377 with the checker ({",".join(g.tags)}): {st} {res.get("detail", "")}'
            st = res['status'] = 'missed'
        elif saw or st in ('agree', 'site_verified'):
            st = res['status'] = 'agree'
        else:
            res['detail'] = f'built to read freed memory or to stop, and the run did neither ({",".join(g.tags)}): {st} {res.get("detail", "")}'
            st = res['status'] = 'over_reject'
    if g.family == 'matchview':
        # the breaks and the near misses are exact (area_matchview)
        want = getattr(g, 'expect', None)
        if want == 'safe':
            if st in ('rejected', 'false_reject'):
                res['status'] = 'over_reject'
        elif want == 'always':
            # an error on every build: the check without a flag rejects it
            # a view of a list payload is a view of the subject (#2710):
            # the change of the subject under it is E0370 at the same
            # statement, which is then not repeated as E0377
            codes = ('E0377', 'E0370') if 'viewof' in g.tags else ('E0377',)
            if st != 'rejected' or res.get('code') not in codes:
                res['detail'] = f'built to read a freed payload and not rejected without a flag ({",".join(g.tags)}): {st}'
                st = res['status'] = 'missed'
        elif want == 'may':
            if st != 'false_reject' or res.get('code') != 'E0377':
                res['detail'] = f'the twin of a `var` parameter changed and not rejected with the checker ({",".join(g.tags)}): {st}'
                st = res['status'] = 'missed'
            else:
                st = res['status'] = 'agree'
        elif want == 'pinned_branch':
            if st not in ('agree', 'false_reject'):
                res['detail'] = f'a pinned list changed in an arm that views its element and not rejected with the checker ({",".join(g.tags)}): {st}'
                st = res['status'] = 'missed'
            elif st == 'false_reject':
                st = res['status'] = 'agree'
        elif st != 'agree':
            # accepted without a flag, rejected with the checker, and the
            # run stops at the pin of the list
            res['detail'] = f'built to stop at the pin of the list and did not ({",".join(g.tags)}): {st}'
            st = res['status'] = 'missed'
    if g.family in ('matchheld', 'typeview'):
        # accepted without a flag, and the run goes to its end with the
        # numbers the arm matched (area_matchheld, area_typeview): the hold
        # kept the payload, or the arm's view went to the parked value. With the checker the change that may reach the subject
        # is E0377 (`reject_ran`; `false_reject` for a near miss the "may"
        # also covers), and a break the checker accepts fails.
        # A loop over a view holds the subject of the arm for the round as
        # the loop over the list does (#2759): no exception for it.
        if st in ('clean', 'false_reject') and g.safe:
            st = res['status'] = 'agree'
        elif st == 'reject_ran' and not g.safe and res.get('code') == 'E0377':
            st = res['status'] = 'agree'
        elif st in ('clean', 'reject_ran'):
            res['detail'] = f'a subject that is replaced under its arm and no E0377 with the checker ({",".join(g.tags)})'
            st = res['status'] = 'missed'
        elif st != 'missed':
            res['detail'] = f'a held subject: {st} ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'over_reject' if st == 'rejected' else 'missed'
    if g.family == 'typefor':
        # accepted without a flag, and the run goes to its end with the
        # numbers the arm matched (area_typefor): the arm's view, held at
        # the element, went to the parked value. With the checker the
        # change is E0377 (`reject_ran`; `false_reject` for a near miss),
        # but for a list in a field behind a handle that a function value
        # assigns, which the checker does not follow (#2135): accepted
        # there, and the run is clean all the same.
        unfollowed = 'field' in g.tags
        if st in ('clean', 'false_reject') and (g.safe or unfollowed):
            st = res['status'] = 'agree'
        elif st == 'reject_ran' and not g.safe and res.get('code') == 'E0377':
            st = res['status'] = 'agree'
        elif st in ('clean', 'reject_ran'):
            res['detail'] = f'an element that is replaced under the arm of its for variable and no E0377 with the checker ({",".join(g.tags)})'
            st = res['status'] = 'missed'
        elif st != 'missed':
            res['detail'] = f'a for variable matched by type: {st} ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'over_reject' if st == 'rejected' else 'missed'
    if g.family == 'typeptr':
        # accepted without a flag, and the run does what the model says
        # (area_typeptr): a read that is to stop stops at the pointer's
        # check, and every other read gives the number the arm matched.
        # What the checker says is not this area's subject (the pointer
        # that outlives the arm is E0376, the change the arm may see is
        # E0377 and covers near misses too): the run is.
        ended = res.get('panic') in ('stale pointer dereference', 'dangling stack pointer to frame')
        if g.safe:
            if st in ('clean', 'false_reject'):
                st = res['status'] = 'agree'
            elif st != 'missed':
                res['detail'] = f'a pointer that is good and the run stopped: {st} ({",".join(g.tags)}): {res.get("detail", "")}'
                st = res['status'] = 'missed'
        elif st in ('agree', 'disagree', 'site_verified', 'vouched') and ended:
            st = res['status'] = 'agree'
        elif st == 'rejected' and res.get('code') == 'E0377':
            # the change is one the arm's own function shows (a closure of
            # the function that writes the subject, run while a pointer the
            # function kept is still to be read): an error on every build
            st = res['status'] = 'agree'
        elif st != 'missed':
            res['detail'] = f'a pointer that ended and the read did not stop at its check: {st} ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'missed'
    if g.family == 'lentresult':
        # exact in both directions (area_lentresult). A break: accepted
        # without a flag, E0376 with the checker, and the run stops at the
        # check of the stale pointer or at the pin of the list, with no
        # memory error. A near miss: accepted in every mode, a clean run.
        ended = res.get('panic') in ('stale pointer dereference', 'list changed while')
        if g.safe:
            if st in ('rejected', 'false_reject', 'reject_ran'):
                res['detail'] = f'a near miss that is rejected ({",".join(g.tags)}): {res.get("detail", "")}'
                st = res['status'] = 'over_reject'
            elif st != 'clean':
                res['detail'] = f'a near miss that does not run clean ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
        elif st in ('agree', 'site_verified') and ended and 'E0376' in str(res.get('detail', '')):
            st = res['status'] = 'agree'
        elif st == 'rejected':
            res['detail'] = f'a stale result that is rejected without a flag ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'over_reject'
        elif st != 'missed':
            res['detail'] = f'a stale result that is not E0376 with the checker and a stop at run time ({",".join(g.tags)}): {st} {res.get("panic")} {res.get("detail", "")}'
            st = res['status'] = 'missed'
    if g.family in ('ifaceheld', 'carried'):
        # accepted without a flag, and the run goes to its end with the
        # numbers the callee was lent (area_ifaceheld, area_carried): the
        # hold or the copy kept the value. What the checker says of the call is not this area's
        # subject (a place behind a handle is one the operand rule does not
        # follow): a build that fails, a wrong number, a memory error or a
        # leak is.
        if st in ('clean', 'reject_ran', 'false_reject'):
            st = res['status'] = 'agree'
        elif st != 'missed':
            res['detail'] = f'a kept operand: {st} ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'missed'
    if g.family == 'undermethod':
        # exact in both directions (area_undermethod). A break: the call
        # that runs the method is E0377 with the checker on, a default
        # build accepts it and the run goes to its end with the numbers of
        # the element (the round reads it where it lies). A near miss:
        # every function is verified and the run is clean. A wrong number,
        # a memory error and a leak fail both.
        if g.safe:
            if st in ('rejected', 'false_reject', 'reject_ran'):
                res['detail'] = f'a near miss that is rejected ({",".join(g.tags)}): {res.get("detail", "")}'
                st = res['status'] = 'over_reject'
            elif st != 'clean':
                res['detail'] = f'a near miss that does not run clean ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
        elif st == 'reject_ran' and res.get('code') == 'E0377':
            st = res['status'] = 'agree'
        elif st != 'missed':
            res['detail'] = f'a loop under a method of its own element: {st} ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'missed'
    if g.family in ('ifaceowned', 'ifaceelem', 'partsheld'):
        # accepted without a flag (area_ifaceowned, and area_ifaceelem, where
        # the buffer is the list the element is lent out of). A counted part is
        # retained: the run goes to its end with the numbers the callee was
        # lent. A buffer that moves or is freed is pinned: the run stops at
        # the pin. What the checker says of the call is not this area's
        # subject; a build that fails, a wrong number, a memory error, a
        # leak, a run past a moved buffer and a stop where nothing moved
        # all fail.
        # (the element that is lent, handed to a new owner by remove(): #2310)
        # (a method that grows a list, a map or a set of the value writes
        # inside it: where the operation reads a copy of the value, it is
        # stopped at that statement, before the pin is asked, #2384. So is
        # the near miss that writes an element and leaves the buffer where
        # it is, `within`; where the operation reads the value in place, a
        # type match, it runs on.)
        lent_stop = res.get('panic') == 'a value that is in use was changed'
        stopped = lent_stop or res.get('panic') in ('list changed while', 'of an element that is in use')
        if g.family == 'partsheld' and 'within' in g.tags:
            # stopped where the element is written, and nowhere else (#2876)
            stopped = lent_stop
        if getattr(g, 'expect', None) == 'stop':
            if stopped:
                st = res['status'] = 'agree'
            elif st != 'missed':
                res['detail'] = f'built to stop where what the value owns is changed and did not ({",".join(g.tags)}): {st}: {res.get("detail", "")}'
                st = res['status'] = 'missed'
        elif lent_stop and g.family == 'ifaceowned' and 'within' in g.tags:
            st = res['status'] = 'agree'
        elif (g.family == 'ifaceowned' and 'within' in g.tags and ('arg' in g.tags or 'later' in g.tags) and
              st != 'missed'):
            # the value is an argument: the callee reads a copy of it
            res['detail'] = f'an element written in a list of a value a call reads by value, built to stop and did not ({",".join(g.tags)}): {st}: {res.get("detail", "")}'
            st = res['status'] = 'missed'
        elif st in ('clean', 'reject_ran', 'false_reject'):
            st = res['status'] = 'agree'
        elif st != 'missed':
            res['detail'] = f'an interface value changed where it is: {st} ({",".join(g.tags)}): {res.get("detail", "")}'
            st = res['status'] = 'missed'
    if g.family == 'paramcheck' and st not in ('ironc_crash', 'cfail', 'timeout', 'switch', 'elide'):
        # exact in both directions (area_paramcheck): one error of the code
        # in the default mode and the code in the two others, or accepted
        # in the three, a clean run and the output computed
        want = getattr(g, 'expect', None)
        modes = res.get('modes') or []
        what = f'({",".join(g.tags)}): {st} {modes} {res.get("detail", "")}'
        if want == 'safe':
            if st in ('rejected', 'false_reject', 'reject_ran') or any(rc != 0 for rc, _ in modes):
                res['detail'] = 'a near miss that is rejected ' + what
                st = res['status'] = 'over_reject'
            elif st != 'clean' or 'printed' in res:
                res['detail'] = f'a near miss that does not run as computed {what} {res.get("printed", "")}'
                st = res['status'] = 'missed'
        elif (st != 'rejected' or len(modes) != 3 or modes[0] != [1, [want]]
              or any(rc != 1 or want not in codes for rc, codes in modes[1:])):
            res['detail'] = f'code runs between the check and the read and the read is not one {want} ' + what
            st = res['status'] = 'missed'
    if g.family == 'ifacepay':
        # the run-time check sees every break and the near misses are exact
        # (area_ifacepay): a break that is accepted and a near miss that is
        # rejected or does not run clean fail. A change under a condition
        # may not happen in this run.
        if g.safe:
            if st == 'false_reject':
                # (a pointer stored again by a function is added to the
                # stale one: `store_adds`, below)
                if not known_reject(g.tags):
                    st = res['status'] = 'over_reject'
            elif st != 'clean':
                res['detail'] = f'a near miss that does not run clean ({",".join(g.tags)}): {st} {res.get("detail", "")}'
                st = res['status'] = 'missed'
        elif st == 'clean' or (st == 'reject_ran' and not getattr(g, 'maybe', False)):
            res['detail'] = f'built to stop at the read of a pointer into a replaced value ({",".join(g.tags)}): {st}'
            st = res['status'] = 'missed'
        elif st in ('agree', 'site_verified') and res.get('panic') != 'stale pointer dereference':
            res['detail'] = f'stopped elsewhere ({",".join(g.tags)}): {res.get("panic")}'
            st = res['status'] = 'missed'
    if g.family == 'chanreach' and g.safe and st == 'false_reject' and 'chan_outlives' not in g.tags:
        # the near misses are exact: the local outlives the channel
        res['status'] = 'over_reject'
    if st == 'clean' and getattr(g, 'must', False):
        res['status'] = 'missed'
        res['detail'] = 'every function is verified and the program breaks a rule ' \
                        f'no run-time check sees ({",".join(g.tags)})'
    tags = [g.family] + g.tags
    if res['status'] in ('disagree', 'missed'):
        k = area_gap(tags)
        if k:
            res['status'] = 'known_gap'
            res['gap'] = k
    if res['status'] == 'false_reject':
        # a function the analysis did not finish is unverified with no
        # reason: "unfinished means unverified" (manual 6.9.2)
        k = known_reject(tags) or ('unfinished' if res.get('code') is None else None)
        if k:
            res['status'] = 'known_gap'
            res['gap'] = k
    return res


# Areas of #1111 that are not generated, with the reason.
NOT_GENERATED = {
    'library boundary': 'a library built with `ironc build` and a consumer of its stub '
                        'under `--borrow-check=strict`: two builds and a link per program, '
                        'and a consumer of a checked stub fails to link today (duplicate '
                        'constructors, "Linking a checked stub consumer" in BORROW-CHECK.md); '
                        'tests/integration/borrow_stub.sh covers the shapes by hand',
    'weak handles, nocopy lending': 'generated by pf_borrow.py (life: `takeh`, `weak`; '
                                    'iter: `nocopy`), not again here',
}
