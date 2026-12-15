<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Math reference**
>
> All 143 raymath functions bound as idiomatic Iron methods on `Vector2` / `Vector3` / `Vector4`, `Matrix`, `Quaternion`, plus `RMath.*` scalar helpers.

## Scalars {#scalars}

`DEG2RAD`, `RAD2DEG` and `EPSILON` are `Float32` constants of the binding.

### `RMath.clamp(value, min, max: Float32) -> Float32` {#rmath-clamp}

Category: [Scalars](#scalars) · raylib: `Clamp`

Clamp `value` to `[min, max]`.

```iron
val x = Float32(1.5)
val c = RMath.clamp(x, Float32(0.0), Float32(1.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1062) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `RMath.lerp(start, end, amount: Float32) -> Float32` {#rmath-lerp}

Category: [Scalars](#scalars) · raylib: `Lerp`

Linear interpolation: `start + (end - start) * amount`.

```iron
val mid = RMath.lerp(Float32(0.0), Float32(10.0), Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1063) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `RMath.normalize(value, start, end: Float32) -> Float32` {#rmath-normalize}

Category: [Scalars](#scalars) · raylib: `Normalize`

Inverse lerp — map `value` in `[start, end]` to `[0, 1]`.

```iron
val x = Float32(1.5)
val t = RMath.normalize(x, Float32(0.0), Float32(10.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1064) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `RMath.wrap(value, min, max: Float32) -> Float32 / remap(value, in_start, in_end, out_start, out_end) / float_equals(x, y)` {#rmath-wrap}

Category: [Scalars](#scalars) · raylib: `Wrap / Remap / FloatEquals`

Wrap around a range; remap between ranges; epsilon-aware equality.

```iron
val angle = Float32(90.0)
val w = RMath.wrap(angle, Float32(-3.14159), Float32(3.14159))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1065) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

## Vector2 {#vector2}

### `Vector2.zero() / Vector2.one() -> Vector2` {#vector2-zero}

Category: [Vector2](#vector2) · raylib: `Vector2Zero / Vector2One`

Origin / ones vectors.

```iron
val o = Vector2.zero()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1076) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.add / subtract / multiply / divide(v, other) -> Vector2` {#vector2-add}

Category: [Vector2](#vector2) · raylib: `Vector2Add / Subtract / Multiply / Divide`

Component-wise arithmetic.

```iron
val a = Vector2(Float32(100.0), Float32(300.0))
val b = Vector2(Float32(200.0), Float32(300.0))
val sum = Vector2.add(a, b)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1078) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.add_value / subtract_value(v, scalar: Float32) -> Vector2` {#vector2-add-value}

Category: [Vector2](#vector2) · raylib: `Vector2AddValue / SubtractValue`

Scalar broadcast add/subtract.

```iron
val v = Vector2(Float32(3.0), Float32(4.0))
val shifted = Vector2.add_value(v, Float32(1.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1079) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.scale(v, scale: Float32) / negate(v) / invert(v) -> Vector2` {#vector2-scale}

Category: [Vector2](#vector2) · raylib: `Vector2Scale / Negate / Invert`

Scalar multiply, component negate, reciprocal.

```iron
val v = Vector2(Float32(3.0), Float32(4.0))
val s = Vector2.scale(v, Float32(2.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1089) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.length(v) / length_sqr(v) -> Float32` {#vector2-length}

Category: [Vector2](#vector2) · raylib: `Vector2Length / LengthSqr`

Euclidean magnitude + squared magnitude (cheaper for comparisons).

```iron
val v = Vector2(Float32(3.0), Float32(4.0))
val len = Vector2.length(v)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1082) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.dot_product(v, other) / distance(v, other) / distance_sqr(v, other) -> Float32` {#vector2-dot}

Category: [Vector2](#vector2) · raylib: `Vector2DotProduct / Distance / DistanceSqr`

Dot product, Euclidean distance between points.

```iron
val a = Vector2(Float32(100.0), Float32(300.0))
val b = Vector2(Float32(200.0), Float32(300.0))
val d = Vector2.dot_product(a, b)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1084) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.angle(v, other) / line_angle(start, end) -> Float32` {#vector2-angle}

Category: [Vector2](#vector2) · raylib: `Vector2Angle / LineAngle`

Angle between two vectors; angle of a line (radians).

```iron
val v1 = Vector2(Float32(1.0), Float32(0.0))
val v2 = Vector2(Float32(0.0), Float32(1.0))
val a = Vector2.angle(v1, v2)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1087) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.normalize(v) / transform(v, mat: Matrix) -> Vector2` {#vector2-normalize}

Category: [Vector2](#vector2) · raylib: `Vector2Normalize / Transform`

Unit-length version; affine-transform a Vector2 by a Matrix.

```iron
val direction = Vector2(Float32(3.0), Float32(4.0))
val unit = Vector2.normalize(direction)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1093) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.lerp(v, other, amount) / move_towards(v, target, max_distance) / reflect(v, normal)` {#vector2-lerp}

Category: [Vector2](#vector2) · raylib: `Vector2Lerp / MoveTowards / Reflect`

Linear interpolate; step toward target with distance cap; bounce vector off a normal.

```iron
val a = Vector2(Float32(100.0), Float32(300.0))
val b = Vector2(Float32(200.0), Float32(300.0))
val mid = Vector2.lerp(a, b, Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1095) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.min / max / clamp(v, min, max: Vector2) / clamp_value(v, min, max: Float32) / equals(v, other) / refract(v, n, r)` {#vector2-min-max}

Category: [Vector2](#vector2) · raylib: `Vector2Min / Max / Clamp / ClampValue / Equals / Refract`

Component-wise min/max/clamp, scalar-range clamp, epsilon equals, Snell-law refraction.

```iron
val v = Vector2(Float32(3.0), Float32(4.0))
val clamped = Vector2.clamp(v, Vector2.zero(), Vector2.one())
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1097) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector2.rotate(v, angle: Float32) -> Vector2` {#vector2-rotate}

Category: [Vector2](#vector2) · raylib: `Vector2Rotate`

Rotate vector by angle (radians).

```iron
val v = Vector2(Float32(3.0), Float32(4.0))
val r = Vector2.rotate(v, Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1099) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

## Vector3 {#vector3}

### `Vector3.zero() / one() -> Vector3` {#vector3-zero}

Category: [Vector3](#vector3) · raylib: `Vector3Zero / Vector3One`

Origin / ones vectors.

```iron
val o = Vector3.zero()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1121) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.add / subtract / multiply / divide(v, other) -> Vector3` {#vector3-add}

Category: [Vector3](#vector3) · raylib: `Vector3Add / Subtract / Multiply / Divide`

Component-wise arithmetic.

```iron
val a = Vector3(Float32(-1.0), Float32(0.0), Float32(0.0))
val b = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val sum = Vector3.add(a, b)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1123) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.add_value / subtract_value(v, scalar) / scale(v, scalar) / negate / invert` {#vector3-scalar-ops}

Category: [Vector3](#vector3) · raylib: `Vector3AddValue / SubtractValue / Scale / Negate / Invert`

Scalar ops.

```iron
val v = Vector3(Float32(1.0), Float32(2.0), Float32(3.0))
val s = Vector3.scale(v, Float32(2.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1124) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.cross_product(v, other) / perpendicular(v) -> Vector3` {#vector3-cross}

Category: [Vector3](#vector3) · raylib: `Vector3CrossProduct / Perpendicular`

Cross product; arbitrary perpendicular.

```iron
val u = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val v = Vector3(Float32(1.0), Float32(2.0), Float32(3.0))
val n = Vector3.cross_product(u, v)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1129) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.length(v) / length_sqr(v) / distance(v, other) / distance_sqr(v, other) / dot_product(v, other) -> Float32` {#vector3-length}

Category: [Vector3](#vector3) · raylib: `Vector3Length / LengthSqr / Distance / DistanceSqr / DotProduct`

Metric scalars.

```iron
val player = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val enemy = Vector3(Float32(5.0), Float32(0.0), Float32(5.0))
val d = Vector3.distance(player, enemy)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1131) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.angle(v, other) -> Float32` {#vector3-angle}

Category: [Vector3](#vector3) · raylib: `Vector3Angle`

Angle between two 3D vectors (radians).

```iron
val forward = Vector3(Float32(0.0), Float32(0.0), Float32(-1.0))
val target_dir = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val a = Vector3.angle(forward, target_dir)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1136) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.normalize(v) / project(v, other) / reject(v, other) -> Vector3` {#vector3-normalize}

Category: [Vector3](#vector3) · raylib: `Vector3Normalize / Project / Reject`

Unit vector; projection onto line; orthogonal-component rejection.

```iron
val dir = Vector3(Float32(3.0), Float32(0.0), Float32(4.0))
val unit = Vector3.normalize(dir)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1139) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.ortho_normalize(v, other) -> (Vector3, Vector3)` {#vector3-ortho-normalize}

Category: [Vector3](#vector3) · raylib: `Vector3OrthoNormalize`

Gram-Schmidt orthonormalization of two vectors — returns mutually-perpendicular unit vectors.

```iron
val a = Vector3(Float32(-1.0), Float32(0.0), Float32(0.0))
val b = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val (u, v) = Vector3.ortho_normalize(a, b)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1161) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.transform(v, mat: Matrix) / rotate_by_quaternion(v, q: Quaternion) / rotate_by_axis_angle(v, axis, angle)` {#vector3-transform}

Category: [Vector3](#vector3) · raylib: `Vector3Transform / RotateByQuaternion / RotateByAxisAngle`

Affine-transform by Matrix; rotate by quaternion or axis-angle.

```iron
val forward = Vector3(Float32(0.0), Float32(0.0), Float32(-1.0))
val up = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
val r = Vector3.rotate_by_axis_angle(forward, up, Float32(0.1))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1142) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.lerp(v, other, amount) / move_towards(v, target, max_distance) / cubic_hermite(v1, tangent1, v2, tangent2, t) / reflect(v, normal) / refract(v, n, r)` {#vector3-lerp}

Category: [Vector3](#vector3) · raylib: `Vector3Lerp / MoveTowards / CubicHermite / Reflect / Refract`

Interpolation family.

```iron
val a = Vector3(Float32(-1.0), Float32(0.0), Float32(0.0))
val b = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val mid = Vector3.lerp(a, b, Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1146) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.min / max / clamp / clamp_value / equals / barycenter / unproject` {#vector3-min-max}

Category: [Vector3](#vector3) · raylib: `Vector3Min / Max / Clamp / ClampValue / Equals / Barycenter / Unproject`

Component min/max/clamp; barycentric coords in triangle; unproject from screen back to world.

```iron
val p = Vector3(Float32(0.25), Float32(0.25), Float32(0.0))
val a = Vector3(Float32(-1.0), Float32(0.0), Float32(0.0))
val b = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val c = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
val bary = Vector3.barycenter(p, a, b, c)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1149) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector3.to_float_v(v: Vector3) -> Float3` {#vector3-to-float-v}

Category: [Vector3](#vector3) · raylib: `Vector3ToFloatV`

Pack into a 3-float struct for shader uniform upload.

```iron
val v = Vector3(Float32(1.0), Float32(2.0), Float32(3.0))
val packed = Vector3.to_float_v(v)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1160) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

## Vector4 {#vector4}

### `Vector4.zero() / one() -> Vector4` {#vector4-zero}

Category: [Vector4](#vector4) · raylib: `Vector4Zero / Vector4One`

Constant constructors.

```iron
val o = Vector4.zero()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1172) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector4.add / subtract / multiply / divide / scale / negate / add_value / subtract_value` {#vector4-add}

Category: [Vector4](#vector4) · raylib: `Vector4Add / Subtract / Multiply / Divide / Scale / Negate`

Component-wise arithmetic.

```iron
val v = Vector4(Float32(1.0), Float32(2.0), Float32(3.0), Float32(4.0))
val s = Vector4.scale(v, Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1174) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector4.length / length_sqr / dot_product / distance / distance_sqr` {#vector4-length}

Category: [Vector4](#vector4) · raylib: `Vector4Length / ...`

Metric scalars.

```iron
val v = Vector4(Float32(1.0), Float32(2.0), Float32(3.0), Float32(4.0))
val len = Vector4.length(v)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1178) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Vector4.normalize / min / max / lerp / move_towards / invert / equals` {#vector4-normalize}

Category: [Vector4](#vector4) · raylib: `Vector4Normalize / Min / Max / Lerp / MoveTowards / Invert / Equals`

Unit vector + clamp family + interpolation.

```iron
val v = Vector4(Float32(1.0), Float32(2.0), Float32(3.0), Float32(4.0))
val unit = Vector4.normalize(v)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1187) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

## Matrix {#matrix}

### `Matrix.identity() -> Matrix` {#matrix-identity}

Category: [Matrix](#matrix) · raylib: `MatrixIdentity`

4x4 identity.

```iron
val I = Matrix.identity()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1218) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Matrix.determinant(m) / trace(m) -> Float32` {#matrix-determinant}

Category: [Matrix](#matrix) · raylib: `MatrixDeterminant / Trace`

Scalar summaries of a matrix.

```iron
val m = Matrix.identity()
val d = Matrix.determinant(m)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1204) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Matrix.transpose(m) / invert(m) -> Matrix` {#matrix-transpose}

Category: [Matrix](#matrix) · raylib: `MatrixTranspose / Invert`

Transpose + inverse.

```iron
val view = Matrix.look_at(Vector3(Float32(0.0), Float32(5.0), Float32(10.0)), Vector3(Float32(0.0), Float32(0.0), Float32(0.0)), Vector3(Float32(0.0), Float32(1.0), Float32(0.0)))
val inv = Matrix.invert(view)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1206) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Matrix.add / subtract / multiply(m, other) -> Matrix` {#matrix-add}

Category: [Matrix](#matrix) · raylib: `MatrixAdd / Subtract / Multiply`

Element-wise add/subtract, matrix-matrix multiply (composition).

```iron
val view = Matrix.look_at(Vector3(Float32(0.0), Float32(5.0), Float32(10.0)), Vector3(Float32(0.0), Float32(0.0), Float32(0.0)), Vector3(Float32(0.0), Float32(1.0), Float32(0.0)))
val proj = Matrix.perspective(Float32(0.785), Float32(1.333), Float32(0.1), Float32(100.0))
val mvp = Matrix.multiply(view, proj)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1208) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Matrix.translate(x, y, z: Float32) / scale(x, y, z) -> Matrix` {#matrix-translate}

Category: [Matrix](#matrix) · raylib: `MatrixTranslate / Scale`

Build translation / scale matrices.

```iron
val t = Matrix.translate(Float32(1.0), Float32(0.0), Float32(0.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1219) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Matrix.rotate(axis: Vector3, angle: Float32) / rotate_x / rotate_y / rotate_z(angle) / rotate_xyz(angle: Vector3) / rotate_zyx(angle)` {#matrix-rotate}

Category: [Matrix](#matrix) · raylib: `MatrixRotate / RotateX / Y / Z / XYZ / ZYX`

Rotation matrices.

```iron
val r = Matrix.rotate_y(Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1220) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Matrix.frustum(left, right, bottom, top, near, far) / perspective(fovy, aspect, near, far) / ortho(left, right, bottom, top, near, far)` {#matrix-frustum}

Category: [Matrix](#matrix) · raylib: `MatrixFrustum / Perspective / Ortho`

Projection matrices — frustum, perspective, orthographic.

```iron
val proj = Matrix.perspective(Float32(45.0), Float32(1.333), Float32(0.1), Float32(1000.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1227) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Matrix.look_at(eye, target, up: Vector3) -> Matrix` {#matrix-look-at}

Category: [Matrix](#matrix) · raylib: `MatrixLookAt`

Right-handed view matrix pointing camera from `eye` toward `target`.

```iron
val eye = Vector3(Float32(0.0), Float32(5.0), Float32(10.0))
val view = Matrix.look_at(eye, Vector3.zero(), Vector3(Float32(0.0), Float32(1.0), Float32(0.0)))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1230) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Matrix.to_float_v(m: Matrix) -> Float16 / Matrix.decompose(m) -> (Vector3, Quaternion, Vector3)` {#matrix-to-float-v}

Category: [Matrix](#matrix) · raylib: `MatrixToFloatV / Decompose`

Pack to 16-float buffer; decompose into translation, rotation, scale.

```iron
val world = Matrix.translate(Float32(1.0), Float32(2.0), Float32(3.0))
val (t, r, s) = Matrix.decompose(world)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1211) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

## Quaternion {#quaternion}

### `Quaternion.identity() -> Quaternion` {#quaternion-identity}

Category: [Quaternion](#quaternion) · raylib: `QuaternionIdentity`

Identity quaternion (no rotation).

```iron
val q = Quaternion.identity()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1276) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.add / subtract / multiply / divide / scale / add_value / subtract_value` {#quaternion-add}

Category: [Quaternion](#quaternion) · raylib: `QuaternionAdd / Subtract / Multiply / Divide / Scale / AddValue / SubtractValue`

Component-wise arithmetic + quaternion composition (`multiply`).

```iron
val q1 = Quaternion(Float32(0.0), Float32(0.0), Float32(0.0), Float32(1.0))
val q2 = Quaternion(Float32(0.0), Float32(0.7071068), Float32(0.0), Float32(0.7071068))
val combined = Quaternion.multiply(q1, q2)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1257) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.length(q) -> Float32 / normalize(q) / invert(q) -> Quaternion` {#quaternion-length}

Category: [Quaternion](#quaternion) · raylib: `QuaternionLength / Normalize / Invert`

Magnitude / unit / conjugate.

```iron
val q = Quaternion(Float32(0.0), Float32(0.0), Float32(0.0), Float32(1.0))
val unit = Quaternion.normalize(q)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1261) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.lerp(q, other, amount) / nlerp(q, other, amount) / slerp(q, other, amount) / cubic_hermite_spline(q1, out_tangent1, q2, in_tangent2, t)` {#quaternion-lerp}

Category: [Quaternion](#quaternion) · raylib: `QuaternionLerp / Nlerp / Slerp / CubicHermiteSpline`

Interpolation family — `slerp` is the classic spherical lerp for camera / bone interp.

```iron
val q1 = Quaternion(Float32(0.0), Float32(0.0), Float32(0.0), Float32(1.0))
val q2 = Quaternion(Float32(0.0), Float32(0.7071068), Float32(0.0), Float32(0.7071068))
val mid = Quaternion.slerp(q1, q2, Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1267) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.from_axis_angle(axis: Vector3, angle: Float32) -> Quaternion` {#quaternion-from-axis-angle}

<!-- released: `Quaternion.from_axis_angle` compiles but returns a wrong value in v8.0.0-alpha: its arguments arrive one place late (a quarter turn about Z comes back as the identity). -->

Category: [Quaternion](#quaternion) · raylib: `QuaternionFromAxisAngle`

Build quaternion from axis-angle.

```iron
val q = Quaternion.from_axis_angle(Vector3(Float32(0.0), Float32(1.0), Float32(0.0)), Float32(1.57))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1279) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.to_axis_angle(q) -> (Vector3, Float32)` {#quaternion-to-axis-angle}

Category: [Quaternion](#quaternion) · raylib: `QuaternionToAxisAngle`

Decompose quaternion into axis-angle.

```iron
val q = Quaternion(Float32(0.0), Float32(0.0), Float32(0.0), Float32(1.0))
val (axis, angle) = Quaternion.to_axis_angle(q)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1272) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.from_euler(pitch, yaw, roll: Float32) -> Quaternion / to_euler(q) -> Vector3` {#quaternion-from-euler}

<!-- released: `Quaternion.from_euler` compiles but returns a wrong value in v8.0.0-alpha: its arguments arrive one place late (a roll of a quarter turn comes back as the identity). `to_euler` is not affected. -->

Category: [Quaternion](#quaternion) · raylib: `QuaternionFromEuler / ToEuler`

Euler angle ↔ quaternion conversion.

```iron
val q = Quaternion.from_euler(Float32(0.1), Float32(0.2), Float32(0.3))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1280) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.to_matrix(q) -> Matrix / from_matrix(mat: Matrix) -> Quaternion` {#quaternion-to-matrix}

Category: [Quaternion](#quaternion) · raylib: `QuaternionToMatrix / FromMatrix`

4x4 rotation matrix ↔ quaternion roundtrip.

```iron
val q = Quaternion(Float32(0.0), Float32(0.0), Float32(0.0), Float32(1.0))
val m = Quaternion.to_matrix(q)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1271) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.from_vector3_to_vector3(from, to: Vector3) -> Quaternion` {#quaternion-from-vector3}

<!-- released: `Quaternion.from_vector3_to_vector3` compiles but returns a wrong value in v8.0.0-alpha: its arguments arrive one place late (the result is all zeros). -->

Category: [Quaternion](#quaternion) · raylib: `QuaternionFromVector3ToVector3`

Minimum-arc rotation from one vector to another.

```iron
val forward = Vector3(Float32(0.0), Float32(0.0), Float32(-1.0))
val target = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val q = Quaternion.from_vector3_to_vector3(forward, target)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1277) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion.transform(q, mat: Matrix) / equals(q, other) -> Bool` {#quaternion-transform}

Category: [Quaternion](#quaternion) · raylib: `QuaternionTransform / Equals`

Matrix-transform; epsilon-aware equality.

```iron
val q1 = Quaternion(Float32(0.0), Float32(0.0), Float32(0.0), Float32(1.0))
val q2 = Quaternion(Float32(0.0), Float32(0.7071068), Float32(0.0), Float32(0.7071068))
if Quaternion.equals(q1, q2) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L1274) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

## Notes {#notes}

> **Test coverage**
>
> Every method above is exercised in [`tests/manual/raymath_smoke.iron`](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron) with reproducible numeric assertions covering normalized vectors, identity matrices, and axis-aligned rotations.

> **Float32 ABI**
>
> All scalar parameters are `Float32` — byte-identical to raylib's C `float` at the FFI boundary. `Int32` is used for indices/counts; `Bool` for predicates.

## See also {#see-also}

- [Math types](/raylib/reference/types.html#math).
- [3D Drawing](/raylib/reference/draw3d.html) — Camera3D math.
- [Models & Meshes](/raylib/reference/model.html) — Matrix transforms on draws.
