import unittest

from parser import add


class ParserTests(unittest.TestCase):
    def test_add(self) -> None:
        self.assertEqual(add(7, 5), 12)


if __name__ == "__main__":
    unittest.main()
