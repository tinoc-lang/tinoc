./test.sh

cat << 'EOF' > /tmp/test_std_new.tnc
import std.mem;
import std.string;
import std.map;
import std.vec;
import std.math;
import std.term;
import std.io;

proc main(): c_int {
    mut a: mem.Arena = mem.arena_create(mem.kb(64));
    defer mem.arena_destroy(&mut a);

    // 1. std.map (StrMap + backward-shift remove + U64Map + StrPool)
    mut m: map.StrMap = map.strmap_init(&raw mut a);
    @assert(map.strmap_put_u32(&mut m, "alpha", 10));
    @assert(map.strmap_put_u32(&mut m, "beta", 20));
    @assert(!map.strmap_put_u32(&mut m, "alpha", 99));
    mut v: u32 = 0;
    @assert(map.strmap_get_u32(&m, "alpha", &raw mut v) and v == 99);
    @assert(map.strmap_remove(&mut m, "alpha"));
    @assert(!map.strmap_has(&m, "alpha"));
    @assert(map.strmap_has(&m, "beta"));

    mut pool: map.StrPool = map.strpool_init(&raw mut a);
    let s1: str = map.strpool_intern(&mut pool, "tinoc");
    let s2: str = map.strpool_intern(&mut pool, "tinoc");
    @assert(s1 == s2 and s1.ptr == s2.ptr);

    // 2. std.vec (I32Vec + StrVec)
    mut iv: vec.I32Vec = vec.i32vec_init(&raw mut a);
    vec.i32vec_push(&mut iv, 10);
    vec.i32vec_push(&mut iv, 20);
    vec.i32vec_push(&mut iv, 30);
    vec.i32vec_ordered_remove(&mut iv, 1);
    @assert(iv.len == 2 and iv.items[0] == 10 and iv.items[1] == 30);

    // 3. std.math (checked math + bits + <math.h>)
    @assert(math.gcd(48, 18) == 6);
    @assert(math.next_pow2(19) == 32);
    @assert(math.popcount_u64(0xF0F) == 8);
    @assert(math.approx_eq(math.sqrt(81.0), 9.0, 0.0001));
    let ov: i64 = math.add_checked_i64(math.I64_MAX, 1) catch -1;
    @assert(ov == -1);

    // 4. std.string (parse_i64 + split_next)
    let n: i64 = string.parse_i64("-420") catch 0;
    @assert(n == -420);
    mut it: string.SplitIter = string.split_init("a,b,c", 44);
    mut part: str = "";
    @assert(string.split_next(&mut it, &mut part) and part == "a");
    @assert(string.split_next(&mut it, &mut part) and part == "b");
    @assert(string.split_next(&mut it, &mut part) and part == "c");
    @assert(!string.split_next(&mut it, &mut part));

    io.print(term.code(term.has_color(io.STDOUT_FD), term.GREEN));
    io.print("std batch 3 ok");
    io.println(term.code(term.has_color(io.STDOUT_FD), term.RESET));
    return 0;
}
EOF

./out/tinoc run -std=std /tmp/test_std_new.tnc
and rm -f /tmp/test_std_new.tnc
