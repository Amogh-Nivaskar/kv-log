#ifndef TEST_UTIL_H
#define TEST_UTIL_H

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define COLOR_GREEN "\033[32m"
#define COLOR_RESET "\033[0m"

// color only when printing to a terminal, so redirected output stays plain;
// setting NO_COLOR turns it off as well
static inline int use_color(void)
{
    const char *no_color = getenv("NO_COLOR");

    return isatty(STDOUT_FILENO) && (no_color == NULL || no_color[0] == '\0');
}

static inline void print_passed(const char *name)
{
    if (use_color())
        printf("%s: " COLOR_GREEN "passed" COLOR_RESET "\n", name);
    else
        printf("%s: passed\n", name);
}

// the last line of every test; prints the name of the enclosing function
#define TEST_PASSED() print_passed(__func__)

#endif
