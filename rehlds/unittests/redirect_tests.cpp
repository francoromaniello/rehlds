#include "precompiled.h"
#include "rehlds_tests_shared.h"
#include "cppunitlite/TestHarness.h"
#include "sv_redirect.h"

static netadr_t MakeAdr(unsigned char a, unsigned char b, unsigned char c, unsigned char d, unsigned short port)
{
	netadr_t adr;
	Q_memset(&adr, 0, sizeof(adr));
	adr.type = NA_IP;
	adr.ip[0] = a;
	adr.ip[1] = b;
	adr.ip[2] = c;
	adr.ip[3] = d;
	adr.port = htons(port);
	return adr;
}

static bool MatchLine(const char *line, const netadr_t &adr)
{
	redirect_whitelist_entry_t entry;
	if (!SV_Redirect_ParseWhitelistLine(line, &entry))
		return false;
	return SV_Redirect_EntryMatch(&entry, &adr);
}

TEST(WhitelistExactIpPort, Redirect, 1000)
{
	redirect_whitelist_entry_t entry;
	CHECK("exact ip:port parses", SV_Redirect_ParseWhitelistLine("127.0.0.1:28015", &entry));

	netadr_t same = MakeAdr(127, 0, 0, 1, 28015);
	netadr_t otherPort = MakeAdr(127, 0, 0, 1, 28016);
	netadr_t otherIp = MakeAdr(127, 0, 0, 2, 28015);

	CHECK("exact matches same ip:port", SV_Redirect_EntryMatch(&entry, &same));
	CHECK("exact rejects a different port", !SV_Redirect_EntryMatch(&entry, &otherPort));
	CHECK("exact rejects a different ip", !SV_Redirect_EntryMatch(&entry, &otherIp));
}

TEST(WhitelistIpOnlyAllPorts, Redirect, 1000)
{
	// An entry with no port matches that IP on every port.
	CHECK("ip-only matches port 27015", MatchLine("192.168.1.50", MakeAdr(192, 168, 1, 50, 27015)));
	CHECK("ip-only matches port 27016", MatchLine("192.168.1.50", MakeAdr(192, 168, 1, 50, 27016)));
	CHECK("ip-only rejects a different ip", !MatchLine("192.168.1.50", MakeAdr(192, 168, 1, 51, 27015)));
}

TEST(WhitelistOctetWildcard, Redirect, 1000)
{
	// A "*" octet matches any value of that octet; combined with ip-only it is a whole subnet, all ports.
	CHECK("subnet matches .10", MatchLine("192.168.1.*", MakeAdr(192, 168, 1, 10, 27015)));
	CHECK("subnet matches .200 other port", MatchLine("192.168.1.*", MakeAdr(192, 168, 1, 200, 40000)));
	CHECK("subnet rejects a different /24", !MatchLine("192.168.1.*", MakeAdr(192, 168, 2, 10, 27015)));

	CHECK("wildcard first octet", MatchLine("*.168.1.10", MakeAdr(10, 168, 1, 10, 27015)));
	CHECK("wildcard first octet rejects mismatch", !MatchLine("*.168.1.10", MakeAdr(10, 169, 1, 10, 27015)));
}

TEST(WhitelistAnyIp, Redirect, 1000)
{
	// Both "*.*.*.*" and "0.0.0.0" mean any IP.
	CHECK("all-wildcard matches anything", MatchLine("*.*.*.*", MakeAdr(8, 8, 8, 8, 27015)));
	CHECK("0.0.0.0 matches anything", MatchLine("0.0.0.0", MakeAdr(203, 0, 113, 7, 27015)));
	CHECK("0.0.0.0 matches loopback too", MatchLine("0.0.0.0", MakeAdr(127, 0, 0, 1, 28015)));

	// "0.0.0.0:27015" means any IP but only that port.
	CHECK("any-ip fixed port matches", MatchLine("0.0.0.0:27015", MakeAdr(203, 0, 113, 7, 27015)));
	CHECK("any-ip fixed port rejects other port", !MatchLine("0.0.0.0:27015", MakeAdr(203, 0, 113, 7, 27016)));
}

TEST(WhitelistCrossHost, Redirect, 1000)
{
	// Cross-host destinations (non-loopback, other subnets) are handled exactly like same-host ones: the
	// matcher never special-cases loopback, so the forward path does not assume same-host.
	CHECK("public /24 matches", MatchLine("198.51.100.*", MakeAdr(198, 51, 100, 23, 27015)));
	CHECK("remote exact ip:port matches", MatchLine("203.0.113.5:27015", MakeAdr(203, 0, 113, 5, 27015)));
	CHECK("remote ip-only any port matches", MatchLine("10.20.30.40", MakeAdr(10, 20, 30, 40, 50000)));
}

TEST(WhitelistCommentsAndBlanks, Redirect, 1000)
{
	redirect_whitelist_entry_t entry;
	CHECK("blank line is not an entry", !SV_Redirect_ParseWhitelistLine("", &entry));
	CHECK("whitespace line is not an entry", !SV_Redirect_ParseWhitelistLine("   \t ", &entry));
	CHECK("slash comment is not an entry", !SV_Redirect_ParseWhitelistLine("// 127.0.0.1", &entry));
	CHECK("hash comment is not an entry", !SV_Redirect_ParseWhitelistLine("# a comment", &entry));
	CHECK("leading whitespace entry parses", SV_Redirect_ParseWhitelistLine("   127.0.0.1:28015", &entry));
	CHECK("trailing inline comment is stripped", SV_Redirect_ParseWhitelistLine("127.0.0.1:28015 // dust2 box", &entry));
	netadr_t stripped = MakeAdr(127, 0, 0, 1, 28015);
	CHECK("stripped entry still matches", SV_Redirect_EntryMatch(&entry, &stripped));
}

TEST(WhitelistMalformedRejected, Redirect, 1000)
{
	redirect_whitelist_entry_t entry;
	CHECK("octet over 255 rejected", !SV_Redirect_ParseWhitelistLine("256.0.0.1", &entry));
	CHECK("too few octets rejected", !SV_Redirect_ParseWhitelistLine("1.2.3", &entry));
	CHECK("too many octets rejected", !SV_Redirect_ParseWhitelistLine("1.2.3.4.5", &entry));
	CHECK("port zero rejected", !SV_Redirect_ParseWhitelistLine("1.2.3.4:0", &entry));
	CHECK("port over 65535 rejected", !SV_Redirect_ParseWhitelistLine("1.2.3.4:70000", &entry));
	CHECK("non-numeric octet rejected", !SV_Redirect_ParseWhitelistLine("a.b.c.d", &entry));
	CHECK("non-numeric port rejected", !SV_Redirect_ParseWhitelistLine("1.2.3.4:abc", &entry));
}

TEST(WhitelistNamedMenuEntries, Redirect, 1000)
{
	redirect_whitelist_entry_t entry;

	// A concrete address with a friendly name is both a validation rule and a /server menu option.
	CHECK("named concrete parses", SV_Redirect_ParseWhitelistLine("127.0.0.1:27016  Dust2 Arena", &entry));
	CHECK("name captured", !Q_strcmp(entry.name, "Dust2 Arena"));
	CHECK("named concrete is a menu option", SV_Redirect_EntryIsMenuOption(&entry));
	netadr_t m = MakeAdr(127, 0, 0, 1, 27016);
	CHECK("named concrete still matches as a rule", SV_Redirect_EntryMatch(&entry, &m));

	// A wildcard rule is validation-only even if it carries a name: never a menu option.
	CHECK("named wildcard parses", SV_Redirect_ParseWhitelistLine("192.168.1.*  My LAN", &entry));
	CHECK("named wildcard is NOT a menu option", !SV_Redirect_EntryIsMenuOption(&entry));

	// A concrete address with no name is a rule but not a menu option.
	CHECK("unnamed concrete parses", SV_Redirect_ParseWhitelistLine("203.0.113.5:27015", &entry));
	CHECK("unnamed concrete is NOT a menu option", !SV_Redirect_EntryIsMenuOption(&entry));

	// A named address with no explicit port is not concrete (all ports), so not a menu option.
	CHECK("named port-less parses", SV_Redirect_ParseWhitelistLine("10.0.0.5  Any Port Box", &entry));
	CHECK("named port-less is NOT a menu option", !SV_Redirect_EntryIsMenuOption(&entry));
}

TEST(WhitelistDisplayAddress, Redirect, 1000)
{
	redirect_whitelist_entry_t entry;

	// forward display name: the forward address is matched/redirected; display is only shown.
	CHECK("forward+display+name parses", SV_Redirect_ParseWhitelistLine("127.0.0.1:27016  189.73.135.209:27016  Aztec", &entry));
	CHECK("display captured verbatim", !Q_strcmp(entry.display, "189.73.135.209:27016"));
	CHECK("name captured after display", !Q_strcmp(entry.name, "Aztec"));
	netadr_t fwd = MakeAdr(127, 0, 0, 1, 27016);
	CHECK("validation uses the forward address", SV_Redirect_EntryMatch(&entry, &fwd));
	netadr_t disp = MakeAdr(189, 73, 135, 209, 27016);
	CHECK("validation does NOT use the display address", !SV_Redirect_EntryMatch(&entry, &disp));
	CHECK("forward+display+name is a menu option", SV_Redirect_EntryIsMenuOption(&entry));

	// A display address with no trailing name.
	CHECK("forward+display parses", SV_Redirect_ParseWhitelistLine("127.0.0.1:27017  198.51.100.4:27017", &entry));
	CHECK("display captured without a name", !Q_strcmp(entry.display, "198.51.100.4:27017"));
	CHECK("no name present", !entry.hasName);

	// No display: a non-address token is the friendly name, display stays empty (old format preserved).
	CHECK("name-only still parses", SV_Redirect_ParseWhitelistLine("127.0.0.1:27018  Datacore", &entry));
	CHECK("no display for a name-only line", entry.display[0] == '\0');
	CHECK("name-only name captured", !Q_strcmp(entry.name, "Datacore"));
}

TEST(WhitelistListMatch, Redirect, 1000)
{
	const char *lines[] = {
		"// same-host test targets",
		"127.0.0.1:28016",
		"127.0.0.1:28017",
		"# a whole cross-host subnet, all ports",
		"203.0.113.*",
	};

	redirect_whitelist_entry_t entries[8];
	int count = 0;
	for (int i = 0; i < (int)ARRAYSIZE(lines); i++)
	{
		if (SV_Redirect_ParseWhitelistLine(lines[i], &entries[count]))
			count++;
	}
	CHECK("three entries parsed (two comments skipped)", count == 3);

	netadr_t allowedLocal = MakeAdr(127, 0, 0, 1, 28016);
	netadr_t allowedRemote = MakeAdr(203, 0, 113, 99, 27015);
	netadr_t blockedPort = MakeAdr(127, 0, 0, 1, 28015);
	netadr_t blockedIp = MakeAdr(8, 8, 8, 8, 28016);

	CHECK("allowed local destination", SV_Redirect_ListMatch(entries, count, &allowedLocal));
	CHECK("allowed remote destination", SV_Redirect_ListMatch(entries, count, &allowedRemote));
	CHECK("blocked: right ip wrong port", !SV_Redirect_ListMatch(entries, count, &blockedPort));
	CHECK("blocked: off-list ip", !SV_Redirect_ListMatch(entries, count, &blockedIp));
}
