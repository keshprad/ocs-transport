# Historical four-Spark hardware RoCEv2 run

Run ID `20261130T201608Z-four-spark-hardware`.

- **MTU 1500** remains the source for the reported comparison.
- **MTU 4200** is superseded by [`20261130T203806Z-four-spark-hardware-mtu4200`](../20261130T203806Z-four-spark-hardware-mtu4200/results.json). The old third trial overlapped an allreduce memif smoke test on Spark-04, with both using CPU 5. The comparison uses three fresh MTU 4200 trials.

[Original report](results.json), [raw endpoint logs and traces](endpoints.tar.gz), and [port snapshots](port-state.tar.gz) remain available. The superseded logs are the `mtu-4200-trial-*` entries in the endpoint archive. [Current comparison](comparison.json).
