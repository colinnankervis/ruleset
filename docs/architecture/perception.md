# Perception of a ruleset

Rulesets define server-side behavior (simulation and communication).
Clients and agents each maintain their own perception of that ruleset.

- **Client**: presentation  
  The presentation contract renders the local map (live 9×9 at full intensity, remembered cells dimmer, player fixed at viewport center, map slides underneath, etc.).

- **Agent**: readout  
  The C-layer map readout is the sparse local map the agent maintains. Lisp queries it for pathfinding, search, and decision-making. No rendering occurs. Live window vs remembered cells are distinguished for the readout the same way the presentation distinguishes them for display.

Both are non-authoritative caches. The server-side belief maps are the source of truth. The terms “presentation” and “readout” name the two consumer-side perceptions of the same ruleset.
