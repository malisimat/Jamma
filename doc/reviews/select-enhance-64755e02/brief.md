# Selection enhancement merge review

Reviewed 827acf9c through 40615daf on feature/select-enhance, including the approved initial rack edits. Local master is an ancestor. The branch is ready for a local fast-forward based on independent source review and Debug x64 native tests.

| Commit | Result |
| --- | --- |
| 7a8cdbac | Preserve sibling faders while suppressing overlapping rack controls. |
| f9e59bc7 | Skip stale linked undo, retain retryable edits and restore both stereo gains. |
| abf4ea3a | Finalize a captured drag before hiding its rack. |
| 99e7cd38 | Recognize detached, expired and rebound single controls. |
| 40615daf | Adopt prepared deletion at a block boundary, retain generation-specific routing, and bound recorded MIDI release work. |

The live callback keeps running through writer cleanup. Existing busy checks can reject an edit before adoption. A publisher pin protects accepted audio data if owner finalization throws. Full project recovery after an allocation failure remains unverified.

The full native suite passed 2558 enabled tests. Seven focused tests passed ten runs each. Reload tests covered surviving mixed media, MIDI automation, stereo routing and Station sends. The committed scanner found no policy or whitespace violations. See plan.md for commands and binary identity, and findings for the independent review history.

The tests use fake devices and plugins. They do not prove race freedom or a worst-case latency bound. Before relying on a particular live setup, exercise deletion and undo in a disposable session at the actual ASIO buffer size with the intended plugins, then save and reopen it. No remote fetch, push or merge was performed.
