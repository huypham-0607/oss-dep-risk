"""Verifies a profile's finished index: the C++ checks, plus the doc-id lookup.

startorch_cpp.verify_index checks the index files (docs/lexical_opt.md §5.2).
The lookup is a separate file written by the tokenizer, so it is checked here:
it must open, and hold at least N documents, or mapped ids from the index would
point past its end. Run after every build and after every copy to another
machine.

Typical usage example:

    result = verify_profile(profile("msmarco"))
    print(result.summary())
"""

from dataclasses import dataclass, field
from pathlib import Path

from startorch._native import startorch_cpp
from startorch.lexical.doc_id_lookup import DocIdLookup
from startorch.utils.paths import Profile


@dataclass(frozen=True)
class Check:
    """One check's outcome, from C++ or from this module.

    Attributes:
        name: Short id, e.g. "term order".
        description: The property, in a sentence.
        failures: How many terms or files break it.
        examples: The first few failures, described.
    """
    name: str
    description: str
    failures: int
    examples: list[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return self.failures == 0


@dataclass(frozen=True)
class Verification:
    """Everything verify_profile found.

    Attributes:
        meta_path: The index's metadata.bin.
        report: The C++ report on the index files.
        checks: Every check that ran: the C++ ones in order, then the lookup's.
    """
    meta_path: Path
    report: startorch_cpp.VerifyReport
    checks: list[Check]

    @property
    def ok(self) -> bool:
        return self.report.loaded and all(check.ok for check in self.checks)

    def summary(self) -> str:
        """Returns the result as text, one line per check, failures with examples."""
        r = self.report
        lines = [f"Index {self.meta_path}"]
        if r.loaded:
            lines.append(
                f"  {r.term_count:,} terms, {r.block_count:,} blocks, N = {r.n_docs:,}, "
                f"{r.posting_file_count:,} posting files; checked in {r.seconds:.1f} s"
            )
        width = max(len(check.name) for check in self.checks)
        for check in self.checks:
            if check.ok:
                lines.append(f"  ok      {check.name:<{width}}  {check.description}")
                continue
            lines.append(f"  FAILED  {check.name:<{width}}  {check.description} ({check.failures:,} failures)")
            lines += [f"            {example}" for example in check.examples]
            if check.failures > len(check.examples):
                lines.append(f"            ... and {check.failures - len(check.examples):,} more")
        if not r.loaded:
            lines.append("  The index did not load, so nothing else was checked.")
        failed = sum(not check.ok for check in self.checks)
        lines.append("The index is valid." if self.ok else f"The index has problems: {failed} of {len(self.checks)} checks failed.")
        return "\n".join(lines)


def check_lookup(lookup_file: Path, n_docs: int) -> Check:
    """Checks that the doc-id lookup opens and covers every mapped id below N.

    The lookup can hold more documents than N: documents with no tokens at the
    end of the mapped range have no length entry, so N stops before them.

    Args:
        lookup_file: The profile's doc-id lookup.
        n_docs: N from the index's metadata.

    Returns:
        The lookup check, failed once if the lookup is unreadable or too short.
    """
    name, description = "lookup", "The doc-id lookup opens, and holds at least N documents"
    try:
        count = len(DocIdLookup(lookup_file))
    except (OSError, ValueError) as e:
        return Check(name, description, 1, [f"{lookup_file}: {e}"])
    if count < n_docs:
        return Check(name, description, 1, [
            f"{lookup_file} holds {count:,} documents, but the index's N is {n_docs:,}: "
            f"the lookup is from another build"
        ])
    return Check(name, description, 0)


def verify_profile(p: Profile) -> Verification:
    """Verifies a profile's index files and its doc-id lookup.

    Args:
        p: The profile whose index to check.

    Returns:
        Every check's outcome. A broken index is reported, never raised.
    """
    report = startorch_cpp.verify_index(p.meta_path)
    checks = [Check(c.name, c.description, c.failures, list(c.examples)) for c in report.checks]
    if report.loaded:
        checks.append(check_lookup(p.lookup_file, report.n_docs))
    return Verification(p.meta_path, report, checks)
