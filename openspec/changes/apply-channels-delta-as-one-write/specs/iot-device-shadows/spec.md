## ADDED Requirements

### Requirement: A channels delta applies as one write
Active channels with exactly the same group label SHALL have the same role. The device SHALL check a `channels` delta against the configuration the whole delta leads to, not channel by channel. A channel that is invalid on its own, or whose change of state, group label or role breaks the rule in that configuration, SHALL keep its current configuration, and the check SHALL be repeated without it until the remaining channels hold. A channel that keeps its state, group label and role SHALL NOT be refused by the rule. Those SHALL be applied and reported. The ack nulls every channel of the delta, applied or not.

#### Scenario: A group changes role
- **WHEN** a delta sets role `battery` on every active channel of a `load` group
- **THEN** every channel of the group is applied and reported as `battery`

#### Scenario: A channel switched on with the group's new role
- **WHEN** a delta switches on an inactive channel of a group and sets the same new role on it and on the group's active channels
- **THEN** all of them are applied

#### Scenario: One channel of the group is invalid
- **WHEN** a delta changes the role of a whole group, one of its channels also carries an invalid phase, and a channel outside the group gets a new label
- **THEN** no channel of the group changes, and the new label is applied

#### Scenario: Part of a group
- **WHEN** a delta changes the role of one of two active channels of a group
- **THEN** the channel is refused and keeps its role

#### Scenario: Another edit beside a refused role
- **WHEN** a delta changes the role of one channel of a group and the label of another
- **THEN** the role is refused and the label is applied
