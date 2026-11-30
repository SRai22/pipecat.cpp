# Contributing

Issues and pull requests are welcome. Please open pull requests against `develop`.

- Build and test as described in `README.md`; `ctest` must pass.
- The source tree and names mirror Python Pipecat. Say in the pull request when behavior differs from upstream.
- Add a test for new behavior. Wait for events with `wait_until` / `wait_until_frame`, not fixed sleeps.
- Do not commit API keys, model files, recordings, transcripts or other personal data.
- Contributions are licensed under the project's BSD 2-Clause license (see `LICENSE`).
