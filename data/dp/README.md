# SM8750 DisplayPort PHY Tables (`data/dp/`)

Clean-room deterministic register-value tables for the Xiaomi Pad 8 Pro (`piano`, SM8750) QMP v8 USB3/DP Combo PHY, extracted by [`tooling/dp/dp-phy-tables.py`](../../tooling/dp/dp-phy-tables.py) from the pinned Ubuntu piano kernel (`yzddmr6/linux-sm8750-piano` @ `7f8d6bedde479a01f4a05d6d0581b43c7fd20a01`).

- `qmp-sm8750-dp.tbl` — Canonical PHY layout, link-rate VCO dividers (RBR / HBR / HBR2 / HBR3; board cap HBR2 5400 Mbps), SerDes common & per-rate tables, TX shared table, AUX CFG0..9, and 4×4 swing/pre-emphasis matrices.
- `MANIFEST` — SHA-256 and per-section entry counts verified by `python3 tooling/dp/dp-phy-tables.py check data/dp`.

Regenerate / verify:

```bash
python3 tooling/dp/dp-phy-tables.py extract <linux-sm8750-piano-repo> data/dp
python3 tooling/dp/dp-phy-tables.py manifest data/dp > data/dp/MANIFEST
python3 tooling/dp/dp-phy-tables.py check data/dp --src <linux-sm8750-piano-repo>
```
