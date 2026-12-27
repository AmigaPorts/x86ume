/* SPDX-License-Identifier: MPL-2.0 */

extern int main(void);

// The standalone HUNK starts at the first instruction and returns in D0.
// Only report PASS after the driver's test has completed successfully.
int start(void)
{
    int result = main();

    return result ? result : 0x50415353;
}
