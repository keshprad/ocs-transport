from dataclasses import dataclass

HOSTS = ("spark-04", "spark-03", "spark-01")
MACHINE = {"spark-04": "spark-7e64", "spark-03": "spark-016e", "spark-01": "spark-28a3"}
PHASES = ("dpdk-to-hardware", "hardware-to-dpdk")
QPS = 16
WORKERS = 4
SIZE = 1 << 20
WRITES = 1024
SAMPLES = 3
DPDK_MTU = 4200
PATH_MTUS = {1500: 1024, 4200: 4096}
GATE = 28872
RUN_SECONDS = 1500


@dataclass(frozen=True)
class Endpoint:
    host: str
    pci: str
    interface: str
    suffix: int
    dpdk_cpu: int
    app_cpu: int

    @property
    def address(self):
        return f"198.18.126.{self.suffix}"

    @property
    def sender(self):
        # READ requests run at the payload destination. The chart still
        # measures payload leaving Spark-04 in both layouts.
        return self.host != HOSTS[0]

    @property
    def role(self):
        return "tx" if self.sender else "rx"

    def transport(self, phase):
        return "dpdk" if (self.host == HOSTS[0]) == (phase == PHASES[0]) else "hw"


FIRST = (
    30240,
    Endpoint("spark-04", "0000:01:00.0", "enp1s0f0np0", 2, 5, 9),
    Endpoint("spark-03", "0000:01:00.1", "enp1s0f1np1", 1, 5, 9),
)
SAME_SECOND = (
    30241,
    Endpoint("spark-04", "0002:01:00.0", "enP2p1s0f0np0", 6, 15, 19),
    Endpoint("spark-03", "0002:01:00.1", "enP2p1s0f1np1", 5, 15, 19),
)
SPLIT_SECOND = (
    30242,
    Endpoint("spark-04", "0002:01:00.1", "enP2p1s0f1np1", 10, 15, 19),
    Endpoint("spark-01", "0002:01:00.0", "enP2p1s0f0np0", 9, 15, 19),
)
LAYOUTS = {"same": (FIRST, SAME_SECOND), "split": (FIRST, SPLIT_SECOND)}
PATHS = (FIRST, SAME_SECOND, SPLIT_SECOND)
PEERS = {local: peer for _, a, b in PATHS for local, peer in ((a, b), (b, a))}
