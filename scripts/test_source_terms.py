# SPDX-License-Identifier: GPL-3.0-or-later

from __future__ import annotations

import importlib.util
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parent / "source-terms.py"
SPEC = importlib.util.spec_from_file_location("source_terms", SCRIPT)
source_terms = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = source_terms
SPEC.loader.exec_module(source_terms)


class TermsTest(unittest.TestCase):
    def test_spdx_file_has_no_separate_terms(self):
        self.assertIsNone(
            source_terms.terms(
                "// SPDX-License-Identifier: MIT\n// Copyright 2020 Someone\n// Permission is granted\n"
            )
        )

    def test_file_without_copyright_returns_none(self):
        self.assertIsNone(source_terms.terms("int main(void) { return 0; }\n"))

    def test_copyright_without_license_terms_returns_none(self):
        self.assertIsNone(source_terms.terms("// Copyright 2020 Someone\nint x;\n"))

    def test_c_block_terms_are_kept_whole(self):
        text = """/* Copyright 2020 Some Project

   Permission is hereby granted, free of charge, to any person obtaining a copy
   of this software and associated documentation files.
*/
#include <stdint.h>
"""
        found = source_terms.terms(text)
        self.assertIsNotNone(found)
        body, key = found
        self.assertIn("Copyright 2020 Some Project", body)
        self.assertIn("Permission is hereby granted", body)
        self.assertNotIn("#include", body)
        self.assertNotIn("copyright", key)
        self.assertIn("permission is hereby granted", key)

    def test_line_comments_stop_at_code(self):
        text = """// Copyright 2021 Another
// Redistribution and use in source and binary forms is permitted.
int value;
// License: something else
"""
        found = source_terms.terms(text)
        self.assertIsNotNone(found)
        body, key = found
        self.assertIn("Redistribution", body)
        self.assertNotIn("something else", body)
        self.assertNotIn("Copyright", key)

    def test_wrapped_copyright_notice_is_removed_from_key(self):
        text = """/*
 * Copyright (c) 2019 The Authors
 * and contributors
 *
 * Permission to use, copy, modify, and distribute this software is granted.
 */
"""
        found = source_terms.terms(text)
        self.assertIsNotNone(found)
        body, key = found
        self.assertIn("The Authors", body)
        self.assertNotIn("The Authors", key)
        self.assertEqual(key, "permission to use, copy, modify, and distribute this software is granted.")

    def test_same_terms_share_one_key(self):
        a = "// Copyright 2020 A\n// Permission is hereby granted, free of charge.\n"
        b = "/* Copyright 2021 B\n * Permission is hereby granted, free of charge.\n */\n"
        fa = source_terms.terms(a)
        fb = source_terms.terms(b)
        self.assertEqual(fa[1], fb[1])

    def test_different_terms_do_not_share_key(self):
        a = "// Copyright 2020 A\n// Permission is hereby granted.\n"
        b = "// Copyright 2020 A\n// Redistribution is permitted.\n"
        self.assertNotEqual(source_terms.terms(a)[1], source_terms.terms(b)[1])

    def test_hash_and_semicolon_comments(self):
        a = "# Copyright 2022 Script\n# Permission is granted to use this.\n"
        found = source_terms.terms(a)
        self.assertIsNotNone(found)
        self.assertIn("Permission is granted", found[0])
        b = "; Copyright 2022 Lisp\n; Permission is granted to use this.\n"
        self.assertIsNotNone(source_terms.terms(b))


class CliTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def test_groups_identical_terms_and_strips_root(self):
        body = "// Copyright 2020 X\n// Permission is hereby granted.\n"
        a = self.write("src/a.c", body)
        b = self.write("src/b.c", body)
        c = self.write("src/c.c", "// SPDX-License-Identifier: MIT\n")
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), str(self.root)],
            input=f"{a}\n{b}\n{c}\n",
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.count("--- "), 1)
        self.assertIn("--- src/a.c and 1 more", proc.stdout)
        self.assertIn("Permission is hereby granted.", proc.stdout)
        self.assertNotIn("c.c", proc.stdout)

    def test_relative_path_without_root_uses_mesa_prefix(self):
        body = "// Copyright 2020 X\n// Permission is granted.\n"
        a = self.write("mesa/src/a.c", body)
        proc = subprocess.run(
            [sys.executable, str(SCRIPT)],
            input=f"{a}\n",
            capture_output=True,
            text=True,
            cwd=self.root,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("--- src/a.c", proc.stdout)

    def test_missing_file_is_skipped(self):
        proc = subprocess.run(
            [sys.executable, str(SCRIPT)],
            input=f"{self.root / 'nope.c'}\n",
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout, "")

    def test_blank_input_produces_nothing(self):
        proc = subprocess.run(
            [sys.executable, str(SCRIPT)],
            input="\n\n",
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout, "")


if __name__ == "__main__":
    unittest.main()
