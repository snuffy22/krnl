#!/usr/bin/env python3
"""Check a native dry run against the x86-64 build dependency order."""
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
import os
from pathlib import Path
import sys
import unittest

sys.dont_write_bytecode = True
import recipes


class Plans(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        os.chdir(Path(__file__).resolve().parents[2])
        cls.plans = recipes.plans()

    def test_dependencies(self):
        installed = {
            "libraries": set(),
            "rivr": {"libc.a", "libcxx.a", "libusr.a"},
            "kernel": {"libc.a"},
            "userspace": {"user/krnl-sh.rv"},
        }
        for name, steps in self.plans.items():
            available = {"build/x86_64/" + path for path in installed[name]}
            for argv in steps:
                self.assertIn(argv[0], ("@rivr", "@mkbz", "/bin/cp"))
                if argv[0] == "@mkbz":
                    self.assertIn("build/x86_64/user/mkbz.elf", available)
                    self.assertTrue(set(argv[1:3]) <= available)
                    available.update(argv[3:])
                    continue
                path = argv[-1] if argv[0] == "/bin/cp" else recipes.output(argv)
                self.assertTrue(path.startswith("build/"), path)
                for arg in argv:
                    if arg.startswith("build/") and arg != path:
                        self.assertIn(arg, available)
                if argv[1] == "krnl-cc" and argv[argv.index("-c") + 1].endswith(".cc"):
                    self.assertIn("-nostdinc", argv)
                    self.assertIn("-Irivr/lib/c", argv)
                available.add(path)

    def test_native_targets(self):
        libraries = self.plans["libraries"]
        self.assertEqual({recipes.output(c) for c in libraries if c[1] == "ar"}, recipes.LIBRARIES)
        rivr = self.plans["rivr"]
        self.assertEqual(recipes.output(rivr[-1]), recipes.COMPILER)
        self.assertEqual([recipes.output(c) for c in rivr[:-1]], [a for a in rivr[-1] if a.endswith(".o")])
        kernel = self.plans["kernel"]
        self.assertEqual(kernel[-1][0], "@mkbz")
        self.assertIn("build/x86_64-efi/krnl.bzImage", kernel[-1])
        efi = next(c for c in kernel if "/subsystem:efi_application" in c)
        self.assertIn("build/x86_64-efi/hal/boot_mods.o", efi)
        self.assertFalse(any("boot_mods_zst.o" in a for c in kernel for a in c))
        userspace = self.plans["userspace"]
        self.assertIn(rivr[-1], userspace)
        self.assertIn("build/x86_64/user/boot/init.elf", [recipes.output(c) for c in userspace if c[1] == "strip"])


if __name__ == "__main__":
    unittest.main()
