# OneDRS R38 retained operator nonce and canonical journal boundary

The R37 review identified inconsistent validation of retained reconciliation
nonces. R38 rejects acknowledgement collisions against all retained original
publication and acknowledgement nonces. Invalid acknowledgement XML is rejected
before mutating the in-memory entry or dispatching SQL.

The journal reader, journal writer, admission metadata persistence and native
material-write authorization now share a pure canonical validator. The validator
rejects malformed nested publications and noncanonical encodings, and disallows
XML declarations, comments and processing instructions outside complete CDATA
spans before parsing. Literal operator data in complete CDATA is preserved.
The native writer still requires exact previous-body comparison and original
publication custody. This change does not reconstruct or discard malformed
historical records or claim lifetime nonce uniqueness beyond retained records.

## Executed validation

- Actual production object compilation: OneDRSAdmission and
  OneDRSOperatorJournal, PASS.
- Real SystemDB/SQLite selected production-source harness: 284 checks PASS,
  including publication/acknowledgement nonce collisions, refusal without SQL,
  malformed nested publication rejection, retained original readback and fresh
  independent acknowledgement.
- Receipt: /root/ls-onedrs-r38-final-22JWlxmH/source-sql/result.json
- Receipt SHA-256: 736b6cfe6898fb5b250e794e70e09bacbe5b6e936d06f97be0435fae849387cd
- git diff --check: PASS.

This isolated test exercises actual SQLite and journal code with explicit
transport and leadership doubles. It earns no native daemon, replicated Raft,
physical fencing, real NAS, live migration, guest custody or deployment credit.
R37 platform validation remains applicable to its unchanged functional sources.
