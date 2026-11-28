#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    const uint8_t *ptr;
    size_t len;
} str_t;

[[maybe_unused]] static inline bool tinoc_str_eq(str_t a, str_t b)
{
    return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0);
}

typedef struct User User;

struct User
{
    str_t username;
    uint8_t age;
};

User make_user(str_t const username, uint8_t const age);

User make_user(str_t const username, uint8_t const age)
{
    return (User){ .username = username, .age = age };
}

int main(void)
{
    User const user = (User){0};
    if ((user.age == 0U) && tinoc_str_eq(user.username, (str_t){ .ptr = (const uint8_t *)"", .len = 0 }))
    {
        return 1;
    }
    return 0;
}
