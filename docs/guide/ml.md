# Tensors and training: `ml`

<!-- doctest-flags: --borrow-check=on -->
<!-- doctest-check-only: running needs the ml backend, which the first build downloads -->

Tensors, automatic differentiation, layers and optimizers on LibTorch, the library under PyTorch. Names follow PyTorch with `Ml` in front.

## Before you start

- `import ml`. The first build downloads the backend (about 130 MB for the processor, more for a GPU). `iron ml status` shows which one is chosen and why; `iron ml install cu132` installs the one for NVIDIA GPUs.
- `iron check` works without it.
- Linux on x86-64 and macOS on arm64 have a backend.

## Every operation can fail

<!-- released:
- An operation gives `MlResult[T]`: `MlResult.Ok(value)` or `MlResult.Err(error)`. One without a value (`backward`, `step`, `zero_grad`) gives `MlError?`, `null` when it worked.
- `MlResult` is not `Result`, so `try` does not take it. Two small functions convert, and the rest of the program reads top to bottom:

```released iron
import ml

func up[T](r: MlResult[T]) -> Result[T, MlError] {
    match r {
        MlResult.Ok(v) -> return Result.Ok(v.copy())
        MlResult.Err(e) -> return Result.Err(e)
    }
}

func done(e: MlError?) -> Result[Void, MlError] {
    if e != null { return Result.Err(e) }
    return Result.Ok()
}

func fit(steps: Int, device: MlDevice) -> Result[Float, MlError] {
    Ml.manual_seed(1)
    val inputs: [Float32] = [0.0, 1.0, 2.0, 3.0]
    val wanted: [Float32] = [1.0, 3.0, 5.0, 7.0]
    val x = try up(Ml.from_float32s(inputs, [4, 1], device))
    val y = try up(Ml.from_float32s(wanted, [4, 1], device))
    val model = try up(MlLinear.new(1, 1))
    try done(model.module().to(device))
    val optimizer = try up(MlOptimizer.sgd(model.parameters(), MlSGDOptions.of(0.1)))
    var last = 0.0
    for i in range(steps) {
        try done(optimizer.zero_grad())
        val guess = try up(model.forward(x))
        val loss = try up(Ml.mse_loss(guess, y))
        try done(loss.backward())
        try done(optimizer.step())
        last = (try up(loss.item())).to_float()
    }
    return Result.Ok(last)
}

func main() {
    match fit(200, MlDevice.cpu()) {
        Result.Ok(loss) -> println("trained: {loss < 0.01}")
        Result.Err(e) -> println(e.to_string())
    }
}
```
-->
<!-- unreleased -->
- An operation gives `Result[T, MlError]`, and one without a value (`backward`, `step`, `zero_grad`) `Result[Void, MlError]`. `try` passes the error on, and the program reads top to bottom:

```iron
import ml

func fit(steps: Int, device: MlDevice) -> Result[Float, MlError] {
    try Ml.manual_seed(1)
    val inputs: [Float32] = [0.0, 1.0, 2.0, 3.0]
    val wanted: [Float32] = [1.0, 3.0, 5.0, 7.0]
    val x = try Ml.from_float32s(inputs, [4, 1], device)
    val y = try Ml.from_float32s(wanted, [4, 1], device)
    val model = try MlLinear.new(1, 1)
    try model.module().to(device)
    val optimizer = try MlOptimizer.sgd(model.parameters(), MlSGDOptions.of(0.1))
    var last = 0.0
    for i in range(steps) {
        try optimizer.zero_grad()
        val guess = try model.forward(x)
        val loss = try Ml.mse_loss(guess, y)
        try loss.backward()
        try optimizer.step()
        last = (try loss.item()).to_float()
    }
    return Result.Ok(last)
}

func main() {
    match fit(200, MlDevice.cpu()) {
        Result.Ok(loss) -> println("trained: {loss < 0.01}")
        Result.Err(e) -> println(e.to_string())
    }
}
```
<!-- /unreleased -->

```output
trained: true
```

## Tensors

- `Ml.from_floats(values, sizes, device)` makes `Float64`; `Ml.from_float32s` makes `Float32`, which layers use, from a list declared `[Float32]`; `Ml.from_ints` makes `Int64`, for class numbers.
- There are no operators on tensors: `a.add_tensor(b)`, `a.mul_tensor(b)`, `a.matmul(b)`. A number has a method of its own: `a.mul_scalar(MlScalar.float(2.0))`.
- `t.sizes()` is a `[Int]`. `t.item()` gives the number of a one-element tensor, `t.to_floats()` a list.
- A `Tensor` is a handle: copying it copies no data. It is freed with its last handle.

<!-- released:
```released iron
import ml

func shape_of(a: Tensor, b: Tensor) -> String {
    match a.matmul(b) {
        MlResult.Ok(c) -> return "{c.sizes()[0]} x {c.sizes()[1]}"
        MlResult.Err(e) -> return e.to_string()
    }
}

func main() {
    match Ml.from_floats([1.0, 2.0, 3.0, 4.0, 5.0, 6.0], [2, 3], MlDevice.cpu()) {
        MlResult.Ok(a) -> {
            match a.transpose_int(0, 1) {
                MlResult.Ok(b) -> println("{shape_of(a, b)}")
                MlResult.Err(e) -> println(e.to_string())
            }
        }
        MlResult.Err(e) -> println(e.to_string())
    }
}
```
-->
<!-- unreleased -->
```iron
import ml

func shape_of(a: Tensor, b: Tensor) -> String {
    match a.matmul(b) {
        Result.Ok(c) -> return "{c.sizes()[0]} x {c.sizes()[1]}"
        Result.Err(e) -> return e.to_string()
    }
}

func main() {
    match Ml.from_floats([1.0, 2.0, 3.0, 4.0, 5.0, 6.0], [2, 3], MlDevice.cpu()) {
        Result.Ok(a) -> {
            match a.transpose_int(0, 1) {
                Result.Ok(b) -> println("{shape_of(a, b)}")
                Result.Err(e) -> println(e.to_string())
            }
        }
        Result.Err(e) -> println(e.to_string())
    }
}
```
<!-- /unreleased -->

```output
2 x 2
```

## A model of your own

- Keep the layers in fields and call `forward` on each. `MlSequential` runs layers in order.
- To train it, the optimizer needs the parameters of every layer: join the lists of `parameters()`.

## A GPU

- `MlDevice.cuda(0)`. Test with `Ml.cuda_is_available()`.
- The model and the data must be on one device: nothing moves by itself. `t.to(device)` gives a copy there; `model.module().to(device)` moves a module.
- Make the optimizer after the model has moved.

## The three most common mistakes

<!-- unreleased -->
`try` on a call that cannot fail, such as `t.sizes()`. And `t.grad()` is a `Tensor?`, null while there is no gradient: test it with `if`.
<!-- /unreleased -->
<!-- released:
`try` on an `MlResult`: convert it first, as `up` does.
-->

<!-- doctest-expect-error: E0340 -->
<!-- released:
```released iron
import ml

func twice(t: Tensor) -> Result[Tensor, MlError] {
    return Result.Ok(try t.add_tensor(t))
}

func main() { println("x") }
```
-->
<!-- unreleased -->
<!-- doctest-expect-error: E0340 -->
```iron
import ml

func rows(t: Tensor) -> Result[Int, MlError] {
    return Result.Ok((try t.sizes())[0])
}

func main() { println("x") }
```
<!-- /unreleased -->

An operator between tensors: call the method.

<!-- doctest-expect-error: E0202 -->
```iron
import ml

func twice(t: Tensor) -> Tensor { return t + t }

func main() { println("x") }
```

`Ml.from_floats` given to a layer: at run time, `mat1 and mat2 must have the same dtype, but got Double and Float`. Use `Ml.from_float32s`.

## More

The [ml guide](../ml.md) has the installation, every layer and optimizer, data loading and checkpoints.
