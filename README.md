# p4sim-tools

Tools for [P4sim](https://github.com/RoboNets-Dresden/p4sim) experiments in ns-3: run a whole experiment from one scenario file, generate topologies with their routes, and send custom-header and tunnelled traffic.

This repository is at an early stage. Its first milestone is "one file, one P4 experiment":

- a scenario file (YAML) that describes switches, P4 programs, flow tables, hosts, links, applications and the results to write, and a runner that builds and runs it in ns-3 without any C++;
- topology generators (line, star, leaf-spine, fat tree) with IPv4 routes for a reference P4 program;
- a traffic generator for Ethernet, VLAN, IPv4, UDP, VXLAN and custom headers, with a receiver that records loss and delay per flow;
- example scenarios, with tests on the ns-3 releases that P4sim supports.

## Layout

The repository is an ns-3 module, like P4sim: clone it into `contrib/` of an ns-3 tree that has P4sim.

```
contrib/p4sim/          P4sim
contrib/p4sim-tools/    this repository
```

## License

Apache License 2.0, as P4sim. See [LICENSE](LICENSE).
