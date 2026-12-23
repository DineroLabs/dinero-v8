# STUN discovery under packet loss

The [first required QUIC job](https://github.com/DineroLabs/dinero-v8/actions/runs/51207007981/job/158164197022) built and passed its QUIC/P2P tests, then failed one of 13 routed network scenarios. In `PUNCH_V4_LOSS`, one endpoint received a STUN observation from only one of the two servers. Its mapping stayed unknown, and the test correctly refused to treat it as endpoint independent. The other 12 scenarios passed. The original job log and allowlisted network evidence were preserved.

The discovery client sent one datagram per server and did not retransmit it. P2P scheduled its next round 30 minutes later. The change retries unanswered transactions after 500 ms, then doubles the interval, while retaining the original round deadline. Retries reuse the transaction ID and server endpoint, retain every distinct server's answer, and stop when the round completes or the client shuts down. A completed watcher's cancellation also prevents it from delaying or expiring a following round.

Two regression tests were run against the original implementation. Both failed because no second request was sent. The tests then passed with the change. No existing network assertion was relaxed or skipped.

| Local check | Result |
| --- | --- |
| Dropped first request is retransmitted with the same bytes and endpoint | Passed |
| Only unanswered servers are retried, retaining both observations | Passed |
| Partial observations complete at the original deadline with bounded retries | Passed |
| Following discovery round does not wait out the previous deadline | Passed |
| Existing parser, transaction, multi-server, fast-reply and shutdown checks | Passed |
| Complete native macOS `StunParse` suite | 11 tests passed |
| Complete Linux x86_64 `StunParse` suite | 11 tests passed |
| Routed IPv4 punch with 5% loss on three WAN interfaces | Passed |
| Both endpoints classified from two STUN server observations | Passed |
| Relay disabled after a successful punch | 10 new blocks synchronized directly, reaching height 13 |

The unit tests use documentation-range endpoints through an injected sender. They do not contact public STUN servers. The routed namespace scenario uses real UDP sockets, two local STUN responders and 5% packet loss. It passed after rebuilding the Linux daemon with the change. Earlier Internet checks in this directory describe the runtime before this STUN retry change. GitHub must also qualify the updated PR head.
