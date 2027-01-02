# CarlaBenchmark: the same sensors through CARLA and Tempo

Times a camera and a lidar on one recorded drive, three ways: with CARLA's own sensors, with Tempo's
through TempoCarlaBridge, and with Tempo's through its own API. It needs two packaged builds of CARLA.
Setup, method and our results are in the
[guide](https://github.com/tempo-sim/Tempo/blob/main/docs/guides/carla-benchmark.md).

```bash
pip install -r requirements.txt
python carla_benchmark.py snapshot --carla-server <stock CARLA> --tempo-server <CARLA with Tempo>
python carla_benchmark.py time     --carla-server <stock CARLA> --tempo-server <CARLA with Tempo>
```

| | |
|---|---|
| `carla_benchmark.py` | Starts the simulators and runs the columns |
| `client.py` | The client: places the cars, adds the sensors, ticks, and notes when the data arrives |
| `tempo_link.py` | The client's use of Tempo's API |
| `rig.py` | The sensors, their settings and the columns |
| `images.py`, `report.py` | The side-by-side images and the table |
| `record_route.py` | Records another drive |
| `data/` | The drive, and CARLA's look for the native camera |
