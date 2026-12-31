"""Build and run the toolkit's tests.

    python tools/fork/test-all.py              everything
    python tools/fork/test-all.py nv2a_vk      only the projects named
    python tools/fork/test-all.py recomp_rs    only the Rust translator's check
    python tools/fork/test-all.py --msvc       with MSVC, for upstream and as a
                                               second opinion

Built with llvm-mingw, the compiler of the games and their releases.
Everything includes the Python tools' tests and the Rust translator's check
(tools/recomp_rs/check.py, no game data), which needs Rust (cargo).

Builds in build/tests-clang (build/tests with --msvc), where each project also
leaves its logs.
"""
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MSVC = "--msvc" in sys.argv
BUILD = ROOT / "build" / ("tests" if MSVC else "tests-clang")
HISTORY = "E:/workspace/test-history.csv"
VCVARS = r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
LLVM_MINGW = "E:/workspace/deps/llvm-mingw-e3ad77d117a4"
# The ones the releases use too; `common/tools/build.py --get-tools` in a game gets them.
CMAKE = "E:/workspace/deps/cmake-bfe6eadb245d/bin"
NINJA = "E:/workspace/deps/ninja-07fc8261b42b"

CMAKE_OPTIONS = [
    "-G", "Ninja",
    f"-DCMAKE_MAKE_PROGRAM={NINJA}/ninja.exe",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DXBOXRECOMP_NV2A_VK=ON",
    "-DXBOXRECOMP_VULKAN_INCLUDE=E:/workspace/deps/vulkan/include",
    "-DXBOXRECOMP_IMGUI=E:/workspace/deps/imgui",
    "-DXBOXRECOMP_D3D8_TEST_MODE=EXTERNAL",
]
if not MSVC:
    CMAKE_OPTIONS += [
        f"-DCMAKE_TOOLCHAIN_FILE={ROOT.as_posix()}/cmake/llvm-mingw.cmake",
        f"-DLLVM_MINGW={LLVM_MINGW}",
    ]

# These measure time, so they run one by one after the others.
RUN_ALONE = ["cpu_one", "host_timer_until", "kernel_tick_count"]

results = {}    # project: "passed", "FAILED" or "not for Windows"


def use_visual_studio():
    """Take over the environment of Visual Studio's x64 prompt, for the compiler
    some of the Python tools' tests call, with our CMake and Ninja first."""
    output = subprocess.check_output(f'"{VCVARS}" >nul 2>nul && set', shell=True, text=True)
    for line in output.splitlines():
        name, value = line.split("=", 1)
        os.environ[name] = value
    os.environ["PATH"] = os.pathsep.join([CMAKE, NINJA, os.environ["PATH"]])


def run(log, command):
    """Run a command at low priority, its output in a log. True if it worked."""
    with open(BUILD / log, "w") as output:
        done = subprocess.run(command, cwd=ROOT, stdout=output, stderr=output,
                              creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
    return done.returncode == 0


def build(project):
    source = ROOT / "tests" / project
    if project == "nv2a_replay":
        source = ROOT / "tools" / project
    folder = BUILD / project / "build"

    # Some projects refuse to configure on Windows, on purpose.
    if not run(f"{project}-configure.log", ["cmake", "-S", source, "-B", folder] + CMAKE_OPTIONS):
        log = (BUILD / f"{project}-configure.log").read_text()
        if "POSIX" in log or "needs an objdump" in log:
            results[project] = "not for Windows"
        else:
            results[project] = "FAILED"
        return

    if not run(f"{project}-build.log", ["cmake", "--build", folder]):
        results[project] = "FAILED"


def test(project):
    folder = BUILD / project / "build"
    command = ["ctest", "--test-dir", folder, "--verbose", "--timeout", "60", "--parallel", "4"]
    passed = run(f"{project}-test.log", command)
    results[project] = "passed" if passed else "FAILED"


def main():
    start = time.time()
    BUILD.mkdir(parents=True, exist_ok=True)
    use_visual_studio()

    # Which projects: the ones named, or all.
    projects = [name for name in sys.argv[1:] if name != "--msvc"]
    everything = not projects
    if everything:
        projects = [file.parent.name for file in ROOT.glob("tests/*/CMakeLists.txt")]
        projects.remove("d3d8_smoke")       # only builds inside the toolkit
        projects.append("nv2a_replay")

    # The Rust translator against the Python's own tests, alongside the
    # rest: about a minute, most of it the Python tests (tools/recomp_rs).
    rust_check = everything or "recomp_rs" in projects
    projects = [p for p in projects if p != "recomp_rs"]
    if rust_check:
        rust_log = open(BUILD / "recomp_rs-test.log", "w")
        rust = subprocess.Popen([sys.executable, "tools/recomp_rs/check.py"], cwd=ROOT,
                                stdout=rust_log, stderr=rust_log,
                                creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)

    # Build them all, then test what was built. Eight projects at a time.
    with ThreadPoolExecutor(8) as pool:
        pool.map(build, projects)
    built = [p for p in projects if p not in results]

    with ThreadPoolExecutor(8) as pool:
        pool.map(test, [p for p in built if p not in RUN_ALONE])
    for project in built:
        if project in RUN_ALONE:
            test(project)

    if everything:
        passed = run("pytest-test.log", [sys.executable, "-m", "pytest", "tools", "-q", "-n", "8"])
        results["pytest"] = "passed" if passed else "FAILED"
    if rust_check:
        results["recomp_rs"] = "passed" if rust.wait() == 0 else "FAILED"
        rust_log.close()
        projects.append("recomp_rs")

    # One line for each run in the history.
    seconds = round(time.time() - start)
    outcomes = list(results.values())
    passed = outcomes.count("passed")
    failed = outcomes.count("FAILED")
    skipped = outcomes.count("not for Windows")
    when = time.strftime("%Y-%m-%d %H:%M")
    with open(HISTORY, "a") as history:
        history.write(f"{when},{ROOT.name}{' msvc' if MSVC else ''},{passed} passed,{failed} failed,{seconds} s\n")

    # Say how it went.
    for project, result in results.items():
        if result == "FAILED":
            print(f"FAILED: {project}, logs in {BUILD}")
    print(f"{passed} passed, {failed} failed, {skipped} not for Windows, {seconds} s")

    # A project without a result was never tested: that is a failure too.
    everyone_counted = all(project in results for project in projects)
    if failed or not everyone_counted:
        print("TESTS FAILED")
        sys.exit(1)
    print("TESTS PASSED")


main()
