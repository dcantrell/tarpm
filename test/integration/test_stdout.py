#
# Copyright The tarpm Project Authors
# SPDX-License-Identifier: GPL-3.0-or-later
#

import os
import subprocess
import unittest
from baseclass import rpmfluff
from baseclass import get_expected_arch
from baseclass import HAVE_RPMFLUFF, SKIP_NO_RPMFLUFF, KEEP_RESULTS
from baseclass import NAME, VER, REL
from baseclass import HAVE_RPM_FORMAT_SIX
from baseclass import RequiresTarpm
from baseclass import TestUnpackSRPM
from test_create import write_minimal_tree

ONE = b"the first file\n"
TWO = b"the second file\n" * 1000
LINKED = b"one set of data for every link\n"


# Base class that builds a package with a few files and runs -xp on it
class StdoutRPM(RequiresTarpm):
    def setUp(self):
        if not HAVE_RPMFLUFF:
            self.skipTest(SKIP_NO_RPMFLUFF)

        super().setUp()
        self.rpm = rpmfluff.SimpleRpmBuild(NAME, VER, REL)
        self.rpm.header += "\n%global __os_install_post %{nil}\n"

        self.rpm.add_installed_file(
            "/usr/share/%s/a.txt" % NAME, rpmfluff.SourceFile("a.txt", ONE)
        )
        self.rpm.add_installed_file(
            "/usr/share/%s/b.txt" % NAME, rpmfluff.SourceFile("b.txt", TWO)
        )
        self.rpm.add_installed_directory("/usr/share/%s/dir" % NAME)
        self.rpm.add_installed_symlink("/usr/share/%s/link.txt" % NAME, "a.txt")

        for name in ["one.txt", "two.txt", "three.txt"]:
            self.rpm.add_installed_file(
                "/usr/share/%s/%s" % (NAME, name),
                rpmfluff.SourceFile(name, LINKED),
            )

        for name in ["two.txt", "three.txt"]:
            self.rpm.section_install += (
                "ln -f $RPM_BUILD_ROOT/usr/share/%s/one.txt "
                "$RPM_BUILD_ROOT/usr/share/%s/%s\n" % (NAME, NAME, name)
            )

        self.rpm.section_install += "touch $RPM_BUILD_ROOT/usr/share/%s/ghost\n" % NAME
        self.rpm.get_subpackage(None).section_files += (
            "%%ghost /usr/share/%s/ghost\n" % NAME
        )

    def tearDown(self):
        super().tearDown()

        if not KEEP_RESULTS:
            self.rpm.clean()

    def build(self):
        self.rpm.do_make()
        self.pkg = self.rpm.get_built_rpm(get_expected_arch())

    # run tarpm in an empty directory and give back what it did
    def tarpm_run(self, args):
        cwd = os.path.join(self.output_dir, "cwd")
        os.makedirs(cwd, exist_ok=True)
        proc = subprocess.Popen(
            [self.tarpm] + args,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=cwd,
        )
        out, err = proc.communicate()

        # no metadata or payload tree is created
        self.assertEqual(os.listdir(cwd), [])
        return proc.returncode, out, err.decode("utf-8")

    def path(self, name):
        return "/usr/share/%s/%s" % (NAME, name)


class StdoutOneFile(StdoutRPM):
    """One file comes out byte for byte, whatever the path looks like"""

    def runTest(self):
        self.build()

        for p in [self.path("b.txt"), "." + self.path("b.txt"), self.path("b.txt")[1:]]:
            rc, out, err = self.tarpm_run(["-x", "-p", "-f", self.pkg, p])
            self.assertEqual(rc, 0, msg=err)
            self.assertEqual(out, TWO, msg=p)
            self.assertEqual(err, "")


class StdoutLongOption(StdoutRPM):
    """--to-stdout and the tar style letters work like -p"""

    def runTest(self):
        self.build()

        rc, out, err = self.tarpm_run(
            ["--extract", "--to-stdout", "-f", self.pkg, self.path("a.txt")]
        )
        self.assertEqual(rc, 0, msg=err)
        self.assertEqual(out, ONE)

        rc, out, err = self.tarpm_run(["xpf", self.pkg, self.path("a.txt")])
        self.assertEqual(rc, 0, msg=err)
        self.assertEqual(out, ONE)


class StdoutPayloadOrder(StdoutRPM):
    """Several files come out in payload order, each one once"""

    def runTest(self):
        self.build()

        rc, out, err = self.tarpm_run(
            [
                "-xpf",
                self.pkg,
                self.path("b.txt"),
                self.path("a.txt"),
                self.path("b.txt"),
            ]
        )
        self.assertEqual(rc, 0, msg=err)
        self.assertEqual(out, ONE + TWO)


class StdoutHardLinks(StdoutRPM):
    """Every name of a hard link set gets the data"""

    def runTest(self):
        self.build()

        # the payload carries the data with one link only
        for name in ["one.txt", "two.txt", "three.txt"]:
            rc, out, err = self.tarpm_run(["-xpf", self.pkg, self.path(name)])
            self.assertEqual(rc, 0, msg=err)
            self.assertEqual(out, LINKED, msg=name)

        rc, out, err = self.tarpm_run(
            ["-xpf", self.pkg, self.path("one.txt"), self.path("three.txt")]
        )
        self.assertEqual(rc, 0, msg=err)
        self.assertEqual(out, LINKED * 2)


class StdoutNotWritable(StdoutRPM):
    """A path with no data to write is an error and the rest still comes out"""

    def runTest(self):
        self.build()

        cases = [
            (self.path("missing.txt"), "is not in the package"),
            ("", "is not in the package"),
            (self.path("dir"), "is a directory"),
            (self.path("link.txt"), "is not a regular file"),
            (self.path("ghost"), "is a %ghost file and not in the payload"),
        ]

        for member, msg in cases:
            rc, out, err = self.tarpm_run(
                ["-xpf", self.pkg, member, self.path("a.txt")]
            )
            self.assertEqual(rc, 1, msg=member)
            self.assertIn(msg, err)
            self.assertEqual(out, ONE, msg=member)


class StdoutVerbose(StdoutRPM):
    """The -v lines go to standard error"""

    def runTest(self):
        self.build()

        rc, out, err = self.tarpm_run(["-xvpf", self.pkg, self.path("a.txt")])
        self.assertEqual(rc, 0, msg=err)
        self.assertEqual(out, ONE)
        self.assertIn("./usr/share/%s/a.txt" % NAME, err)


@unittest.skipUnless(
    HAVE_RPM_FORMAT_SIX, "rpm is older than 6.0.0 and cannot do format 6"
)
class StdoutStrippedPayload(StdoutRPM):
    """A v6 format payload works the same"""

    def setUp(self):
        super().setUp()
        self.rpm.header += "\n%global _rpmformat 6\n"

    def runTest(self):
        self.build()

        rc, out, err = self.tarpm_run(
            ["-xpf", self.pkg, self.path("a.txt"), self.path("two.txt")]
        )
        self.assertEqual(rc, 0, msg=err)
        self.assertEqual(out, ONE + LINKED)


class StdoutSourcePackage(TestUnpackSRPM):
    """The spec file of a source package comes out"""

    def runTest(self):
        self.rpm.do_make()
        pkg = self.rpm.get_built_srpm()
        spec = "%s.spec" % NAME

        proc = subprocess.Popen(
            [self.tarpm, "-xpf", pkg, spec],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        out, err = proc.communicate()
        self.assertEqual(proc.returncode, 0, msg=err)
        self.assertIn(b"Name:", out)


class StdoutBinary(RequiresTarpm):
    """Exercise real payload reads and write errors without rpmfluff."""

    def runTest(self):
        tree = write_minimal_tree(os.path.join(self.output_dir, "tree"))
        pkg = os.path.join(self.output_dir, "binary.rpm")
        data = bytes(range(256)) * 100
        with open(os.path.join(tree, "payload", "binary"), "wb") as f:
            f.write(data)

        subprocess.run([self.tarpm, "-cf", pkg, tree], check=True)
        args = [self.tarpm, "-xvpf", pkg, "/binary", "./binary"]
        cwd = os.path.join(self.output_dir, "empty")
        os.mkdir(cwd)
        result = subprocess.run(args, cwd=cwd, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, data)
        self.assertIn(b"./binary", result.stderr)
        self.assertEqual(os.listdir(cwd), [])

        if os.path.exists("/dev/full"):
            with open("/dev/full", "wb") as full:
                result = subprocess.run(
                    args, cwd=cwd, stdout=full, stderr=subprocess.PIPE
                )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"write", result.stderr)


class StdoutHelp(RequiresTarpm):
    """The to-stdout option shows up in the help output"""

    def runTest(self):
        proc = subprocess.Popen(
            [self.tarpm, "--help"],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        out, err = proc.communicate()
        self.assertEqual(proc.returncode, 0)
        self.assertIn("--to-stdout", out.decode("utf-8"))


class StdoutBadOptions(RequiresTarpm):
    """-p goes with -x alone and needs a path"""

    def runTest(self):
        cases = [
            (
                ["-t", "-p", "-f", self.tarpm, "a"],
                "-p may only be used when extracting",
            ),
            (
                ["-c", "-p", "-f", self.tarpm, "a"],
                "-p may only be used when extracting",
            ),
            (["-x", "-p", "-f", self.tarpm], "-p needs the path of at least one"),
        ]

        for opt in ["-O", "-L", "-S", "-H", "-P"]:
            cases.append(
                (
                    ["-x", "-p", opt, self.output_dir, "-f", self.tarpm, "a"],
                    "-p may not be used with",
                )
            )

        cases.append(
            (["-x", "-p", "-n", "-f", self.tarpm, "a"], "-p may not be used with")
        )

        for args, msg in cases:
            proc = subprocess.Popen(
                [self.tarpm] + args, stdout=subprocess.PIPE, stderr=subprocess.PIPE
            )
            out, err = proc.communicate()
            self.assertEqual(proc.returncode, 1, msg=args)
            self.assertIn(msg, err.decode("utf-8"), msg=args)
            self.assertEqual(out, b"")


class StdoutExtraArgumentWithoutP(RequiresTarpm):
    """Without -p a path is still an unexpected argument"""

    def runTest(self):
        proc = subprocess.Popen(
            [self.tarpm, "-x", "-f", self.tarpm, "a"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        out, err = proc.communicate()
        self.assertEqual(proc.returncode, 1)
        self.assertIn('unexpected argument "a"', err.decode("utf-8"))
