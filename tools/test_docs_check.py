"""Tests of tools/docs_check.py, the checks that keep the docs true and small.

Run from the repo root: python -I tools/test_docs_check.py (docs/architecture/docs-check.md)
"""

import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import docs_check  # noqa: E402

LAYOUT = """# Source layout

| Layer | Folder | Holds | Never includes |
|---|---|---|---|
| 0 | `math/` | Vectors | |
| 0 | `ecs/` | Entities | |
| 1 | `core/` | Timestep | |
| 4 | `assets/` | Loaders | |
| 6 | `render/` | The renderer | `assets/` |

## Known exceptions

"""

TWELVE = "one two three four five six seven eight nine ten eleven twelve"


# Each test builds a small repo of its own in a temporary folder: {relative path: text}.
class RepoTest(unittest.TestCase):
    def repo(self, files):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        for path, text in files.items():
            file = root / path
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text(text, encoding="utf-8", newline="\n")
        return root

    def assertOneProblem(self, problems, *parts):
        self.assertEqual(len(problems), 1, problems)
        for part in parts:
            self.assertIn(part, problems[0])


class Budgets(RepoTest):
    BUDGETS = {"CLAUDE.md": 8, ".claude/rules/docs.md": 4, ".claude/skills/golden/SKILL.md": 4,
               "src/render/CLAUDE.md": 4, "tests/CLAUDE.md": 4, "README.md": 20, "docs/architecture/fog.md": 20,
               "docs/buildlog/phase-01.md": 40, "docs/guide/physics.md": 40}

    def test_files_at_their_budget_pass(self):
        root = self.repo({path: "x" * size * 1024 for path, size in self.BUDGETS.items()})
        self.assertEqual(docs_check.check_budgets(root), [])

    def test_each_kind_of_file_one_byte_over_is_named(self):
        for path, size in self.BUDGETS.items():
            with self.subTest(path=path):
                root = self.repo({path: "x" * (size * 1024 + 1)})
                self.assertOneProblem(docs_check.check_budgets(root), path, f"{size} KB")

    def test_carriage_returns_do_not_count(self):
        root = self.repo({"CLAUDE.md": "xxx\r\n" * 2048})
        self.assertEqual(docs_check.check_budgets(root), [])

    def test_research_has_no_budget(self):
        root = self.repo({"docs/research/WIND.md": "x" * 90 * 1024})
        self.assertEqual(docs_check.check_budgets(root), [])


class RuleLines(RepoTest):
    def test_a_wall_of_prose_is_named_with_its_line(self):
        for path in ["CLAUDE.md", "src/ecs/CLAUDE.md", ".claude/rules/docs.md", ".claude/skills/golden/SKILL.md"]:
            with self.subTest(path=path):
                root = self.repo({path: "# Title\n\n" + "x" * 401 + "\n"})
                self.assertOneProblem(docs_check.check_rule_lines(root), f"{path}:3", "401")

    def test_400_characters_table_rows_code_blocks_and_other_docs_pass(self):
        long = "x" * 500
        root = self.repo({"CLAUDE.md": "x" * 400 + f"\n| {long} |\n```\n{long}\n```\n", "README.md": long})
        self.assertEqual(docs_check.check_rule_lines(root), [])


class RoadmapSteps(RepoTest):
    def problems(self, text):
        return docs_check.check_roadmap_steps(self.repo({"ROADMAP.md": text}))

    def test_a_long_step_substep_or_plain_bullet_is_named_with_its_line(self):
        for start in ["- [ ] ", "- [x] ", "  - [ ] ", "- "]:
            with self.subTest(start=start):
                self.assertOneProblem(self.problems("# Roadmap\n\n" + start + "x" * 121 + "\n"), "ROADMAP.md:3", "121")

    def test_code_link_targets_and_lines_that_are_no_step_do_not_count(self):
        step = "x" * 100 + " `" + "a" * 50 + "` [plan](" + "docs/" * 20 + ")"
        self.assertEqual(self.problems("- [ ] " + "x" * 120 + "\n- [ ] " + step + "\nMilestone: " + "x" * 200), [])

    def test_a_date_in_a_step_is_named(self):
        self.assertOneProblem(self.problems("- [ ] Fog, agreed Nov 25\n"), "ROADMAP.md:1", "Nov 25")
        self.assertOneProblem(self.problems("- [ ] Fog, agreed 2026-11-25\n"), "2026-11-25")

    def test_dates_in_code_and_outside_steps_pass(self):
        self.assertEqual(self.problems("Added Nov 25 2026.\n\n- [ ] Fog (`nov-25`, `Nov 25`)\n"), [])


class Paths(RepoTest):
    def problems(self, line):
        tree = {"src/math/vec3.h": "", "assets/shaders/fog.glsl": "", "external/volk/volk.h": "", "makefile": "",
                "tests/test_main.cpp": "", "docs/INDEX.md": line}
        return docs_check.check_paths(self.repo(tree))

    def test_paths_that_exist_pass(self):
        for span in ["src/math/vec3.h", "math/vec3", "math/", "volk/volk.h", "test_main.cpp", "fog.glsl",
                     "assets/shaders/fog.glsl"]:
            self.assertEqual(self.problems(f"See `{span}`."), [], span)

    def test_a_missing_path_or_file_name_is_named_with_its_line(self):
        for span in ["src/math/vec9.h", "gone/", "gone.cpp", "gone.glsl", "gone.ps1", "docs/GONE.md"]:
            self.assertOneProblem(self.problems(f"\nSee `{span}`."), "docs/INDEX.md:2", f"`{span}`")

    def test_what_is_no_repo_path_passes(self):
        for span in ["build/gone.exe", "assets/forest/gone.glb", "external/streamline/bin/gone.dll", "src/<folder>/",
                     "src/*.cpp", "make run", "--only", "C:\\gone\\x.h", ".mesh", "~/gone.md", "1/2"]:
            self.assertEqual(self.problems(f"See `{span}`."), [], span)
        self.assertEqual(self.problems("```\n`gone.cpp`\n```"), [])

    def test_plans_and_history_may_name_what_is_gone(self):
        root = self.repo({"ROADMAP.md": "`gone.cpp`", "docs/research/WIND.md": "`gone.cpp`",
                          "docs/buildlog/phase-01.md": "`gone.cpp`"})
        self.assertEqual(docs_check.check_paths(root), [])

    def test_the_guide_is_checked(self):
        root = self.repo({"docs/guide/physics.md": "`gone.cpp`"})
        self.assertOneProblem(docs_check.check_paths(root), "docs/guide/physics.md:1")


class Index(RepoTest):
    def test_listed_docs_and_parts_in_their_own_index_pass(self):
        root = self.repo({"docs/INDEX.md": "`docs/LAYOUT.md` `docs/BUILDLOG.md` `docs/ENGINE_GUIDE.md`",
                          "docs/LAYOUT.md": "", "docs/BUILDLOG.md": "`docs/buildlog/phase-01.md`",
                          "docs/buildlog/phase-01.md": "", "docs/ENGINE_GUIDE.md": "`docs/guide/gpu.md`",
                          "docs/guide/gpu.md": ""})
        self.assertEqual(docs_check.check_index(root), [])

    def test_a_missing_doc_is_named_with_its_index(self):
        root = self.repo({"docs/INDEX.md": "docs/LAYOUT.md", "docs/LAYOUT.md": ""})
        self.assertOneProblem(docs_check.check_index(root), "docs/LAYOUT.md", "docs/INDEX.md")
        root = self.repo({"docs/INDEX.md": "`docs/BUILDLOG.md` `docs/buildlog/phase-01.md`", "docs/BUILDLOG.md": "",
                          "docs/buildlog/phase-01.md": ""})
        self.assertOneProblem(docs_check.check_index(root), "docs/buildlog/phase-01.md", "docs/BUILDLOG.md")


class Coverage(RepoTest):
    FILES = ["src/math/vec3.h", "src/math/vec3.cpp", "assets/shaders/fog.glsl", "assets/shaders/fog.frag",
             "assets/shaders/fog.vert", "assets/shaders/fog.comp", "assets/shaders/fog.mesh", "tools/fetch.py",
             "tools/run.ps1"]

    def test_code_under_a_covers_prefix_passes(self):
        root = self.repo({**{file: "" for file in self.FILES}, "tests/fog_test.cpp": "",
                          "docs/architecture/all.md": "# All\n\nCovers: `src/math/`, `assets/shaders/fog`, `tools/`\n"})
        self.assertEqual(docs_check.check_coverage(root), [])

    def test_each_kind_of_code_no_line_claims_is_named(self):
        for file in self.FILES:
            with self.subTest(file=file):
                root = self.repo({file: "", "docs/architecture/all.md": f"Named only: `{file}`\n"})
                self.assertOneProblem(docs_check.check_coverage(root), file)

    def test_covering_docs_gives_each_prefix_its_doc(self):
        root = self.repo({"docs/architecture/a.md": "Covers: `src/a/`, `makefile`\n",
                          "docs/architecture/b.md": "Covers: `src/b/`\n"})
        self.assertEqual(docs_check.covering_docs(root), {"src/a/": "docs/architecture/a.md",
                                                          "makefile": "docs/architecture/a.md",
                                                          "src/b/": "docs/architecture/b.md"})


class Layers(RepoTest):
    def problems(self, file, text, layout=LAYOUT):
        return docs_check.check_layers(self.repo({"docs/LAYOUT.md": layout, file: text}))

    def test_lower_layers_the_own_folder_and_libraries_pass(self):
        text = '#include "math/vec3.h"\n#include "render/gpu/fog.h"\n#include "volk/volk.h"\n#include <vector>\n'
        self.assertEqual(self.problems("src/render/fog.cpp", text), [])

    def test_a_higher_or_the_same_layer_is_named_with_its_line(self):
        self.assertOneProblem(self.problems("src/math/a.h", '\n#include "core/b.h"\n'), "src/math/a.h:2", "core/b.h")
        self.assertOneProblem(self.problems("src/math/a.h", '  #include "ecs/b.h"\n'), "ecs/b.h")

    def test_a_lower_folder_under_never_includes_is_named(self):
        self.assertOneProblem(self.problems("src/render/a.h", '#include "assets/b.h"\n'), "src/render/a.h:1",
                              "assets/")

    def test_parent_paths_are_named(self):
        self.assertOneProblem(self.problems("src/core/a.h", '#include "../math/b.h"\n'), "src root")

    def test_includes_in_comments_are_none(self):
        self.assertEqual(self.problems("src/math/a.h", '// #include "core/b.h"\n'), [])

    def test_a_folder_missing_from_the_table_is_named_once(self):
        root = self.repo({"docs/LAYOUT.md": LAYOUT, "src/new/a.h": "", "src/new/b.h": ""})
        self.assertOneProblem(docs_check.check_layers(root), "src/new/")

    def test_a_known_exception_passes_and_a_stale_one_is_named(self):
        layout = LAYOUT + "- `math/a.h` includes `core/b.h`\n"
        self.assertEqual(self.problems("src/math/a.h", '#include "core/b.h"\n', layout), [])
        self.assertOneProblem(self.problems("src/math/a.h", "", layout), "math/a.h", "no longer happens")


class Repeats(RepoTest):
    def test_twelve_words_in_two_docs_are_named_once_with_both(self):
        # Thirteen shared words are two runs of twelve, still one repeat.
        shared = TWELVE + " thirteen"
        root = self.repo({"CLAUDE.md": shared, "docs/guide/gpu.md": shared.replace(" seven", ",\nSeven")})
        self.assertOneProblem(docs_check.check_repeats(root), "CLAUDE.md", "docs/guide/gpu.md", TWELVE)

    def test_eleven_words_one_doc_code_blocks_and_history_pass(self):
        eleven = TWELVE.rsplit(" ", 1)[0]
        root = self.repo({"CLAUDE.md": TWELVE + "\n\n" + TWELVE, "README.md": eleven,
                          "docs/INDEX.md": f"```\n{TWELVE}\n```", "docs/buildlog/phase-01.md": TWELVE,
                          "docs/research/WIND.md": TWELVE})
        self.assertEqual(docs_check.check_repeats(root), [])


class MistakeFixes(RepoTest):
    LINE = "- [x] A mistake at 3: a hook refuses it: `refuse-sed`\n"

    def test_a_fix_no_row_names_is_a_problem(self):
        root = self.repo({"ROADMAP.md": self.LINE, "docs/MISTAKES.md": "| a | 3 | x | nothing |\n"})
        self.assertOneProblem(docs_check.check_mistake_fix_names(root), "ROADMAP.md:1", "refuse-sed")

    def test_a_fix_named_in_either_file_or_still_open_passes(self):
        for file in ["docs/MISTAKES.md", "docs/MISTAKES_FIXED.md"]:
            root = self.repo({"ROADMAP.md": self.LINE, file: "| a | 3 | x | `refuse-sed` |\n"})
            self.assertEqual(docs_check.check_mistake_fix_names(root), [])
        root = self.repo({"ROADMAP.md": self.LINE.replace("[x]", "[ ]")})
        self.assertEqual(docs_check.check_mistake_fix_names(root), [])


class UndecidedMistakes(RepoTest):
    def found(self, count, prevention):
        rows = f"| Mistake | Count | Last | What |\n|---|---|---|---|\n| It broke | {count} | Nov | {prevention} |\n"
        return docs_check.undecided_mistakes(self.repo({"docs/MISTAKES.md": rows}))

    def test_three_without_an_answer_or_with_cases_since_is_found(self):
        self.assertOneProblem(self.found(3, "care"), "docs/MISTAKES.md:3", "count 3", "It broke")
        self.assertOneProblem(self.found(4, "At 3 the user chose (Nov 25 2026) a table"), "last answered at 3")

    def test_two_or_an_answered_count_is_not(self):
        self.assertEqual(self.found(2, "care"), [])
        for answer in ["At 3 the user chose (Nov 25 2026) a table", "the user approved at 3", "at 3, the user declined"]:
            self.assertEqual(self.found(3, answer), [], answer)

    def test_no_file_finds_none(self):
        self.assertEqual(docs_check.undecided_mistakes(self.repo({})), [])


class Report(RepoTest):
    def warnings(self, line, path="docs/architecture/fog.md"):
        return docs_check.docs_warnings(self.repo({
            path: line, "src/render/fog.h": "struct FogLayer { int densityScale; };\nVK_FORMAT_R16G16_SFLOAT\n",
            "assets/shaders/fog.glsl": "froxelDepth\n", "makefile": "makeName\n", "CMakeLists.txt": "listsName\n",
            "CMakePresets.json": "presetsName\n",
            "src/render/ext.cpp": "VK_KHR_DEDICATED_ALLOCATION_2_EXTENSION_NAME\n"}))

    def test_dates_and_measurements_are_warned_of(self):
        for text in ["built Nov 25", "built 2026-11-25", "takes 5.7 ms", "takes 80 us", "takes 80 µs", "at 60 fps"]:
            self.assertOneProblem(self.warnings(f"\nIt {text}."), "docs/architecture/fog.md:2")

    def test_not_in_code_spans_code_blocks_or_history(self):
        self.assertEqual(self.warnings("`16 ms`\n```\nNov 25\n```"), [])
        self.assertEqual(self.warnings("Nov 25, 5 ms, `goneName`", "docs/buildlog/phase-01.md"), [])

    def test_names_the_code_has_pass(self):
        for span in ["FogLayer", "FogLayer::densityScale", "densityScale()", "froxelDepth", "R16G16_SFLOAT", "fog",
                     "make", "makeName", "listsName", "presetsName", "VK_KHR_dedicated_allocation2"]:
            self.assertEqual(self.warnings(f"`{span}`"), [], span)

    def test_a_name_the_code_no_longer_has_is_warned_of_once(self):
        for span in ["OldLayer", "FogLayer::oldScale", "gone()", "OLD_FORMAT"]:
            self.assertOneProblem(self.warnings(f"`{span}`\n`{span}`"), f"`{span}`")


class Main(RepoTest):
    def run_main(self, root, *arguments):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = docs_check.main(list(arguments), root)
        return code, output.getvalue()

    def test_the_report_prints_warnings_and_mistakes_and_never_fails(self):
        root = self.repo({"README.md": "Since Nov 25.", "docs/MISTAKES.md": "| It broke | 3 | Nov | care |\n"})
        code, output = self.run_main(root, "--report")
        self.assertEqual(code, 0)
        self.assertIn("Nov 25", output)
        self.assertIn("It broke", output)
        self.assertIn("2 docs warnings", output)

    def test_problems_from_every_check_are_gathered_and_fail(self):
        root = self.repo({
            "CLAUDE.md": "x" * (8 * 1024 + 1) + "\n" + TWELVE, "README.md": TWELVE + "\n`gone.cpp`",
            "ROADMAP.md": "- [ ] " + "x" * 121 + "\n" + MistakeFixes.LINE, "docs/LAYOUT.md": LAYOUT,
            "docs/INDEX.md": "", "src/math/a.h": '#include "core/b.h"\n'})
        code, output = self.run_main(root)
        self.assertEqual(code, 1)
        for part in ["over its budget", "CLAUDE.md:1: a line", "ROADMAP.md:1: a step", "`gone.cpp` does not exist",
                     "docs/LAYOUT.md is missing", "Covers: line", "includes `core/b.h`", "repeat", "`refuse-sed`"]:
            self.assertIn(part, output)

    def test_a_clean_repo_passes(self):
        self.assertEqual(self.run_main(self.repo({"README.md": "Since Nov 25."})), (0, ""))


if __name__ == "__main__":
    # The report on stdout: PowerShell 5.1 wraps a program's stderr in error records, which clutter the suite's log.
    unittest.main(testRunner=unittest.TextTestRunner(stream=sys.stdout))
