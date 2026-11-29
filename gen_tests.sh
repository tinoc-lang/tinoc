mkdir -p tests/mod_basic/math tests/mod_basic/shared \
    tests/mod_grouped_reexport/pkg \
    tests/mod_std tests/fake_std \
    tests/mod_neg

# 1. Update tests/helper.tnc and tests/test_modules.tnc
cat << 'EOF' > tests/helper.tnc
pub proc add(a: i32, b: i32): i32
{
    return a + b;
}

pub const HELPER_CONST: i32 = 100;
EOF

cat << 'EOF' > tests/test_modules.tnc
import helper;

proc main(): c_int
{
    if helper.add(10, 20) != 30
    {
        return 1;
    }
    if helper.HELPER_CONST != 100
    {
        return 2;
    }
    return 0;
}
EOF

# 2. Suite: tests/mod_basic (root, relative ., .., as, selective, glob, private fields, enums)
cat << 'EOF' > tests/mod_basic/shared/cfg.tnc
pub const SCALE_FACTOR: i32 = 2;

pkg enum Mode: u8
{
    Fast = 1,
    Safe = 2,
}

pkg proc default_mode(): Mode
{
    return .Safe;
}
EOF

cat << 'EOF' > tests/mod_basic/math/constants.tnc
pub const PI_INT: i32 = 314;
const SECRET_OFFSET: i32 = 999;

proc private_helper(): i32
{
    return SECRET_OFFSET;
}
EOF

cat << 'EOF' > tests/mod_basic/math/vec.tnc
import ..shared.cfg as config;

pub type Scalar = i32;

pub struct Vec2
{
    pub x: Scalar;
    pub y: Scalar;
}

pub struct Rect
{
    pub min: Vec2;
    pub max: Vec2;
    cached_area: Scalar;
}

pub proc make_vec2(x: Scalar, y: Scalar): Vec2
{
    return .{ .x = x, .y = y };
}

pub proc add_vec(a: Vec2, b: Vec2): Vec2
{
    return .{ .x = a.x + b.x, .y = a.y + b.y };
}

pub proc dot_vec(a: Vec2, b: Vec2): Scalar
{
    return (a.x * b.x + a.y * b.y) * config.SCALE_FACTOR / 2;
}

pub proc make_rect(min: Vec2, max: Vec2): Rect
{
    let w: Scalar = max.x - min.x;
    let h: Scalar = max.y - min.y;
    return .{
        .min = min,
        .max = max,
        .cached_area = w * h,
    };
}

pub proc rect_area(r: &Rect): Scalar
{
    return r.&.cached_area;
}
EOF

cat << 'EOF' > tests/mod_basic/main.tnc
import math.vec;
import math.vec : Vec2, add_vec, dot_vec as dot, make_rect, rect_area;
import math.constants.*;
import .shared.cfg as cfg;

proc private_helper(): i32
{
    return 7;
}

proc main(): c_int
{
    let a: Vec2 = vec.make_vec2(3, 4);
    let b: vec.Vec2 = vec.Vec2 { .x = 1, .y = 2 };

    let sum: Vec2 = add_vec(a, b);
    if sum.x != 4 or sum.y != 6
    {
        return 1;
    }

    if dot(a, b) != 11
    {
        return 2;
    }

    let r = make_rect(b, sum);
    if rect_area(&r) != 12
    {
        return 3;
    }

    if PI_INT != 314
    {
        return 4;
    }

    let m: cfg.Mode = cfg.default_mode();
    if m != cfg.Mode.Safe
    {
        return 5;
    }

    if private_helper() != 7
    {
        return 6;
    }

    return 0;
}
EOF

# 3. Suite: tests/mod_grouped_reexport (grouped blocks, pub/pkg re-exports, diamond imports, isolation)
cat << 'EOF' > tests/mod_grouped_reexport/pkg/common.tnc
pub const BASE: i32 = 10;

pub proc bump(x: i32): i32
{
    return x + BASE;
}
EOF

cat << 'EOF' > tests/mod_grouped_reexport/pkg/a.tnc
import .common;

const LOCAL_SEED: i32 = 3;

proc helper(): i32
{
    return common.bump(LOCAL_SEED);
}

pub proc from_a(): i32
{
    return helper();
}
EOF

cat << 'EOF' > tests/mod_grouped_reexport/pkg/b.tnc
import .common;

const LOCAL_SEED: i32 = 5;

proc helper(): i32
{
    return common.bump(LOCAL_SEED);
}

pub proc from_b(): i32
{
    return helper();
}
EOF

cat << 'EOF' > tests/mod_grouped_reexport/pkg/facade.tnc
pub import .a : from_a;
pkg import .b;
pub import .common : BASE as COMMON_BASE;
EOF

cat << 'EOF' > tests/mod_grouped_reexport/main.tnc
import pkg
{
    a as mod_a;
    b : from_b;
    facade : from_a, COMMON_BASE;
    common.*;
}

proc main(): c_int
{
    if mod_a.from_a() != 13
    {
        return 1;
    }
    if from_a() != 13
    {
        return 2;
    }
    if from_b() != 15
    {
        return 3;
    }
    if COMMON_BASE != 10 or BASE != 10
    {
        return 4;
    }
    if bump(5) != 15
    {
        return 5;
    }
    return 0;
}
EOF

# 4. Suite: tests/mod_std + tests/fake_std (-std= flag, std/mod.tnc, std.io, grouped std)
cat << 'EOF' > tests/fake_std/math.tnc
pub proc square(x: i32): i32
{
    return x * x;
}

pkg proc std_internal_only(): i32
{
    return 99;
}
EOF

cat << 'EOF' > tests/fake_std/io.tnc
import .math;

pub const STD_VER: i32 = 1;

pub proc compute_code(x: i32): i32
{
    return math.square(x) + math.std_internal_only();
}
EOF

cat << 'EOF' > tests/fake_std/mod.tnc
pub import .io : STD_VER;
pub import .math : square;
EOF

cat << 'EOF' > tests/mod_std/main.tnc
import std;
import std
{
    io;
    math : square as sq;
}

proc main(): c_int
{
    if std.STD_VER != 1
    {
        return 1;
    }
    if sq(4) != 16
    {
        return 2;
    }
    if io.compute_code(3) != 108
    {
        return 3;
    }
    return 0;
}
EOF

# 5. Negative test fixtures (tests/mod_neg/)
cat << 'EOF' > tests/mod_neg/lib.tnc
proc secret_fn(): i32 { return 1; }

pub struct Box
{
    pub open: i32;
    hidden: i32;
}

pub proc make_box(v: i32): Box
{
    return .{ .open = v, .hidden = v * 2 };
}
EOF

cat << 'EOF' > tests/mod_neg/bad_priv_fn.tnc
import .lib;
proc main(): c_int { return lib.secret_fn(); }
EOF

cat << 'EOF' > tests/mod_neg/bad_priv_field_read.tnc
import .lib;
proc main(): c_int
{
    let b = lib.make_box(5);
    return b.hidden;
}
EOF

cat << 'EOF' > tests/mod_neg/bad_priv_field_init.tnc
import .lib;
proc main(): c_int
{
    let b = lib.Box { .open = 1, .hidden = 2 };
    return b.open;
}
EOF

cat << 'EOF' > tests/mod_neg/bad_std_pkg_leak.tnc
import std.math;
proc main(): c_int { return math.std_internal_only(); }
EOF

cat << 'EOF' > tests/mod_neg/bad_std_no_flag.tnc
import std;
proc main(): c_int { return std.STD_VER; }
EOF

cat << 'EOF' > tests/mod_neg/cyc_a.tnc
import .cyc_b;
pub proc a(): i32 { return cyc_b.b(); }
EOF

cat << 'EOF' > tests/mod_neg/cyc_b.tnc
import .cyc_a;
pub proc b(): i32 { return cyc_a.a(); }
EOF

cat << 'EOF' > tests/mod_neg/bad_cycle.tnc
import .cyc_a;
proc main(): c_int { return cyc_a.a(); }
EOF
