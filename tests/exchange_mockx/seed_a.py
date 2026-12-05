"""Use the pinned cpp_sor seeder with only its Venue A session and liquidity."""

from pathlib import Path
import sys
from tempfile import TemporaryDirectory

sys.path.insert(0, "/opt/mockx")
from examples.cpp_sor import seed_books


class VenueASeeder(seed_books.QuickFixSeedDriver):
    # The pinned bootstrap requests both roles even when given one VenueSpec.
    def wait_for_sessions(self, roles, timeout):
        return super().wait_for_sessions(("SEED_A",), timeout)


def main():
    venues = seed_books.venue_specs("http://venue-a:8101", "")[:1]
    with TemporaryDirectory() as directory:
        defaults, *sessions = Path("examples/cpp_sor/seed_books_docker.cfg").read_text().split("[SESSION]")
        (venue_a,) = [session for session in sessions if "SenderCompID=SEED_A" in session.splitlines()]
        settings = Path(directory) / "seed_a.cfg"
        settings.write_text(defaults + "[SESSION]" + venue_a)
        seed_books.bootstrap(
            venues, seed_books.HttpJsonClient(3), VenueASeeder(str(settings)),
            timeout_seconds=30, poll_interval_seconds=0.1,
        )
    print("Venue A seeded and verified", flush=True)


if __name__ == "__main__":
    main()
