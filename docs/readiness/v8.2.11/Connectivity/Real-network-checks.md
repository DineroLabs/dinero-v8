**v8.2.11 real network connectivity checks — 22 December 2026**

All five scenarios passed on actual Internet links between SJ, NA, EU and this Mac's home router. Every test used disposable regtest data and dedicated ports. The candidate source was `dcd78b8c01e3b99f2734f3c4e1eca138543ea9ab`.

| Scenario | Observed result |
| --- | --- |
| SJ relayed NA and EU | Both endpoints authenticated through the relay, upgraded to direct IPv6 and synchronized ten blocks and three back with the test relay's networking disabled. |
| NA relayed SJ and EU | The same identity checks, direct IPv6 upgrade and ten-plus-three block transfer passed. |
| EU relayed SJ and NA | With IPv6 traffic deliberately dropped on test ports, both nodes upgraded through IPv4. Ten blocks and three back synchronized with relay networking disabled. After the relay process exited, another two blocks in each direction synchronized. |
| Home router to EU | Three STUN responders observed a port-preserving, endpoint-independent mapping. Unsolicited TCP to the test port failed. The Mac and EU automatically registered with both SJ and NA, established direct IPv4 and synchronized ten blocks and three back after both relay processes exited. |
| Direct UDP blocked | SJ and EU authenticated over an encrypted relay through NA. Both remained relayed when the blocked direct attempts timed out. They synchronized ten blocks and three back. Logs independently show compact blocks and block announcements arriving over the relayed peer. Stopping NA's test relay cleared both registration counts and relay-reachability indicators. |

The home test provides a concrete check of My node's data. Both the home node and EU reported two confirmed registrations. After both relay processes exited, both reported zero. The Mac had sent two legacy relay-hint messages and four signed hint messages, with a nonzero last-send time. EU had sent one and six respectively. SJ and NA's logs confirm receiving and storing signed hints. Public-facing test nodes also sent their own address announcements.

Across the five cases, 69 new blocks were mined and checked between endpoint pairs after their initial bootstrap. Direct-path checks included disabling relay networking, and the home case additionally stopped both relay processes. In the UDP-blocked fallback case, the relay remained a full P2P peer, so ordinary P2P could also distribute blocks. Its logs independently establish traffic through the encrypted relay.

All three production daemons retained the same PIDs and start times throughout. Test listeners, stateful firewall rules and cleanup timers were removed. No production daemon was restarted. The branch remains local and Option B was unchanged.

These were functional runs lasting minutes across the three VPS networks and one household router. Physical symmetric NAT and carrier-grade NAT equipment, prolonged stability and the earlier production timeouts were outside these runs. The server test build enabled QUIC and omitted the Orchard backend. The Mac build included Orchard. Both builds identify the candidate commit and retain the existing 8.2.10 version number until release preparation.

Two harness issues are preserved in the raw evidence. The first SJ transfer completed before a logger mishandled a JSON result. Its tips were verified and the reverse transfer passed. The initial home run then exposed an incorrect test assumption about messages and routes. A fresh home scenario passed end to end after that assertion was corrected.

[Measured results](Real-network-results.json)

Full RPC captures, per-node logs, helper scripts and verified archive hashes are retained locally in `the locally retained WAN QA archive`. No GitHub Actions runs or pushes were used.
