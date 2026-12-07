/**
 * @file test_stdin_flags_tty.c
 * @brief Dmod_Stdin_SetFlags/GetFlags against a bound terminal.
 *
 * The DMOD_STDIN_FLAG_* vocabulary names ECHO, CANONICAL and ISIG, but the
 * terminal bound to stdin may run more flags than that - a driver bit no
 * vocabulary knows yet has to survive. The three named bits follow
 * Dmod_Stdin_SetFlags exactly: a binary-protocol receiver (dmell's ymodem
 * command) passes 0 for a plain raw terminal - signal mode off, so the
 * interrupt character in its stream is data again - and a shell line editor
 * round-trips GetFlags() to keep signal mode while it edits. Everything the
 * vocabulary does not name is preserved; the ioctl changes only the bits it
 * speaks.
 *
 * Unlike the other dmlog tests, this one binds DMOD_STDIN to a mock file
 * (dmod_test_stubs.c reports it unbound, which takes the kernel-input path
 * instead), so the strong Dmod_Stdin_SetFlags/GetFlags run their ioctl path
 * against a mock driver that answers the two flag ioctls.
 */
#include "dmlog.h"
#include "dmod.h"
#include "test_common.h"
#include <stdint.h>

// Test counters
int tests_passed = 0;
int tests_failed = 0;

// Weak linker symbols the other tests get from dmod_test_stubs.c - this test
// brings its own stubs (it has to override Dmod_LockStdio differently), so it
// provides them too.
__attribute__((weak)) char __dmod_inputs_start = 0;
__attribute__((weak)) char __dmod_inputs_end = 0;
__attribute__((weak)) char __dmod_inputs_size = 0;
__attribute__((weak)) char __dmod_outputs_start = 0;
__attribute__((weak)) char __dmod_outputs_end = 0;
__attribute__((weak)) char __dmod_outputs_size = 0;

/* The mock terminal's flag ioctls and flags - the values duplicated here
 * exactly like dmlog.c duplicates them, so this test needs no dmtty headers */
#define MOCK_IOCTL_GET_FLAGS 0x1000
#define MOCK_IOCTL_SET_FLAGS 0x1001
#define MOCK_TTY_FLAG_ECHO      ((uint32_t)(1u << 0))
#define MOCK_TTY_FLAG_CANONICAL ((uint32_t)(1u << 1))
#define MOCK_TTY_FLAG_ISIG      ((uint32_t)(1u << 2))
#define MOCK_TTY_FLAG_FUTURE    ((uint32_t)(1u << 5)) /* a flag no vocabulary knows yet */

static uint32_t mock_tty_flags;
static int      mock_answer_flags = 1;   /* 0: a bound file that is not a terminal */
static char     mock_tty_file;           /* the "bound file" handle handed out */
static int      mock_ioctl_calls;

void* Dmod_LockStdio(void* StdHandle)
{
    if (StdHandle == DMOD_STDIN)
    {
        return &mock_tty_file;           /* bound: the ioctl path */
    }
    if (StdHandle == DMOD_STDOUT || StdHandle == DMOD_STDERR || StdHandle == DMOD_STDLOG)
    {
        return NULL;                     /* unbound, like dmod_test_stubs.c */
    }
    return StdHandle;
}

int Dmod_Ioctl(void* File, int Command, void* Arg)
{
    (void)File;
    mock_ioctl_calls++;
    if (!mock_answer_flags)
    {
        return -1;                       /* the mock driver does not speak ioctl at all */
    }
    if (Command == MOCK_IOCTL_GET_FLAGS)
    {
        uint32_t* out = (uint32_t*)Arg;
        if (out == NULL) return -1;
        *out = mock_tty_flags;
        return 0;
    }
    if (Command == MOCK_IOCTL_SET_FLAGS)
    {
        const uint32_t* in = (const uint32_t*)Arg;
        if (in == NULL) return -1;
        mock_tty_flags = *in;
        return 0;
    }
    return -1;
}

// Test: the three named bits follow the call, the unknown flags survive
static void test_setflags_named_bits_follow_the_call(void) {
    TEST_SECTION("Dmod_Stdin_SetFlags: ECHO, CANONICAL and ISIG follow the call; unknown flags survive");

    // A terminal running with everything on, like dmtty's default plus a future flag
    mock_tty_flags = MOCK_TTY_FLAG_ECHO | MOCK_TTY_FLAG_CANONICAL | MOCK_TTY_FLAG_ISIG | MOCK_TTY_FLAG_FUTURE;

    // A binary receiver's raw mode (dmell's ymodem command): signal mode off
    // too, so the interrupt character in the stream is data and not SIGINT...
    int result = Dmod_Stdin_SetFlags(0);
    ASSERT_TEST(result == 0, "SetFlags returns 0 on success");
    ASSERT_TEST(mock_tty_flags == MOCK_TTY_FLAG_FUTURE,
                "SetFlags(0) clears ECHO, CANONICAL and ISIG - only the unknown flag survives");

    // ...and the receiver's restore brings the terminal back exactly
    result = Dmod_Stdin_SetFlags(DMOD_STDIN_FLAG_ECHO | DMOD_STDIN_FLAG_CANONICAL | DMOD_STDIN_FLAG_ISIG);
    ASSERT_TEST(result == 0, "SetFlags returns 0 on success");
    ASSERT_TEST(mock_tty_flags == (MOCK_TTY_FLAG_ECHO | MOCK_TTY_FLAG_CANONICAL | MOCK_TTY_FLAG_ISIG | MOCK_TTY_FLAG_FUTURE),
                "restore brings the three bits back, the unknown flag untouched");

    // A shell line editor (dmell's read_line): GetFlags, drop ECHO|CANONICAL,
    // set - signal mode stays on, Ctrl+C still works while it edits
    uint32_t original = Dmod_Stdin_GetFlags();
    ASSERT_TEST((original & DMOD_STDIN_FLAG_ISIG) != 0, "GetFlags reports ISIG");
    result = Dmod_Stdin_SetFlags(original & ~(DMOD_STDIN_FLAG_ECHO | DMOD_STDIN_FLAG_CANONICAL));
    ASSERT_TEST(mock_tty_flags == (MOCK_TTY_FLAG_ISIG | MOCK_TTY_FLAG_FUTURE),
                "the editor's raw mode keeps signal mode on");
}

// Test: GetFlags maps the terminal flags onto the vocabulary
static void test_getflags_maps_the_vocabulary(void) {
    TEST_SECTION("Dmod_Stdin_GetFlags maps the terminal flags to the vocabulary");

    mock_tty_flags = MOCK_TTY_FLAG_ECHO | MOCK_TTY_FLAG_CANONICAL | MOCK_TTY_FLAG_ISIG | MOCK_TTY_FLAG_FUTURE;
    uint32_t flags = Dmod_Stdin_GetFlags();
    ASSERT_TEST(flags == (DMOD_STDIN_FLAG_ECHO | DMOD_STDIN_FLAG_CANONICAL | DMOD_STDIN_FLAG_ISIG),
                "the three vocabulary bits are reported, the unknown one is not");

    mock_tty_flags = MOCK_TTY_FLAG_ISIG;
    flags = Dmod_Stdin_GetFlags();
    ASSERT_TEST(flags == DMOD_STDIN_FLAG_ISIG, "a terminal with only signal mode reports ISIG");
}

// Test: a bound file that does not answer the read-back keeps the blind set
static void test_setflags_driver_without_flag_ioctls(void) {
    TEST_SECTION("Dmod_Stdin_SetFlags against a bound file without flag ioctls");

    mock_tty_flags = MOCK_TTY_FLAG_ECHO | MOCK_TTY_FLAG_CANONICAL;
    mock_answer_flags = 0;

    int result = Dmod_Stdin_SetFlags(DMOD_STDIN_FLAG_ECHO);
    ASSERT_TEST(result != 0, "the failed set is reported to the caller");
    ASSERT_TEST(mock_tty_flags == (MOCK_TTY_FLAG_ECHO | MOCK_TTY_FLAG_CANONICAL),
                "the mock driver's state was not touched");

    mock_answer_flags = 1;
    mock_tty_flags = 0;
}

int main(void) {
    printf("\n");
    printf("========================================\n");
    printf("     DMOD Stdin Flags (tty) Tests\n");
    printf("========================================\n");

    test_setflags_named_bits_follow_the_call();
    test_getflags_maps_the_vocabulary();
    test_setflags_driver_without_flag_ioctls();

    // Print summary
    printf("\n");
    printf("========================================\n");
    printf("          Test Summary\n");
    printf("========================================\n");
    printf("Tests Passed: " COLOR_GREEN "%d" COLOR_RESET "\n", tests_passed);
    printf("Tests Failed: " COLOR_RED "%d" COLOR_RESET "\n", tests_failed);
    printf("Total Tests:  %d\n", tests_passed + tests_failed);

    if (tests_failed == 0) {
        printf("\n" COLOR_GREEN "All tests passed!" COLOR_RESET "\n\n");
        return 0;
    } else {
        printf("\n" COLOR_RED "Some tests failed!" COLOR_RESET "\n\n");
        return 1;
    }
}
