import os
import unittest

from totals import total_after_discount


class TotalsTests(unittest.TestCase):
    def test_discount(self):
        self.assertEqual(total_after_discount(1000, 15), 850)

    def test_no_discount(self):
        self.assertEqual(total_after_discount(1000, 0), 1000)


if __name__ == "__main__":
    print("PROJ62_TEST_PID={}".format(os.getpid()), flush=True)
    unittest.main()
