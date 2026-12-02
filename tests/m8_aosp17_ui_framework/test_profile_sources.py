#!/usr/bin/env python3
"""Exercise framework manifest selection against local and sparse trees."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/aosp"))
from build_upstream_framework_dex import profile_sources


class ProfileSourcesTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.manifest = self.root / "sources.txt"

    def add_source(self, name):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("// manifest fixture\n", encoding="utf-8")
        return path

    def select(self, rules, inputs):
        self.manifest.write_text(
            "[framework]\nframeworks/base/core/java/Existing.java\n"
            + rules + "\n[services]\nframeworks/base/services/core/java/Service.java\n",
            encoding="utf-8",
        )
        return profile_sources(self.root, inputs, self.manifest)

    def test_java_base_packages_and_recursive_dependencies(self):
        core = "libcore/ojluni/src/main/java"
        util = f"{core}/java/util"
        xml = "libcore/luni/src/main/java/javax/xml"
        files = ("Stack.java", "BitSet.java", "Collections.java", "function/Supplier.java")
        for file in files:
            self.add_source(f"{util}/{file}")
        self.add_source(f"{xml}/transform/Transformer.java")
        inputs = set()
        groups = self.select(
            f"[java-base]\n@package {util}\n@exclude {util}/Collections.java\n"
            f"[java-xml]\n@dir {xml}",
            inputs,
        )
        self.assertEqual(groups["java-base"], [f"{util}/BitSet.java", f"{util}/Stack.java"])
        self.assertEqual(groups["java-xml"], [f"{xml}/transform/Transformer.java"])
        self.assertIn(self.root / util, inputs)
        self.assertIn(self.root / xml / "transform", inputs)
        self.assertNotIn(self.root / util / "function", inputs)

        self.add_source(f"{util}/Timer.java")
        groups = profile_sources(self.root, set(), self.manifest)
        self.assertEqual(groups["java-base"][-1], f"{util}/Timer.java")

    def test_sparse_package_uses_git_tree_and_tracks_revision(self):
        project = self.root / "frameworks/base"
        package = "frameworks/base/core/java/android/transition"
        transition = self.add_source(f"{package}/Transition.java")
        helper = self.add_source(f"{package}/nested/Helper.java")
        git = ("git", "-C", project)
        subprocess.run((*git, "init", "--quiet"), check=True)
        subprocess.run((*git, "add", "."), check=True)
        subprocess.run((*git, "-c", "user.name=Framework Test", "-c",
                        "user.email=framework-test@example.org", "-c", "commit.gpgsign=false",
                        "commit", "--quiet", "-m", "Add Java fixtures"), check=True)
        transition.unlink()
        helper.unlink()
        helper.parent.rmdir()
        transition.parent.rmdir()
        inputs = set()
        groups = self.select(f"@package {package}", inputs)
        self.assertEqual(groups["framework"][-1], f"{package}/Transition.java")
        self.assertIn(project / ".git/HEAD", inputs)
        self.assertIn(transition.parent.parent, inputs)

    def test_exclusion_must_match_a_selected_directory(self):
        package = "frameworks/base/core/java/android/widget"
        self.add_source(f"{package}/Adapter.java")
        with self.assertRaisesRegex(ValueError, "exclusions outside selected directories"):
            self.select(f"@package {package}\n@exclude {package}/Missing.java", set())


if __name__ == "__main__":
    unittest.main()
