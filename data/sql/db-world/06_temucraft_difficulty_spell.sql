-- mod-dynamic-scaling: personal difficulty, the hidden aura that moves the aggro radius per player.
-- SPELL_AURA_MOD_DETECTED_RANGE (92) on the player; the module sets the amount (yards). Change it (and
-- Temucraft.Difficulty.Aggro.SpellId) if 150101 is taken. Re-runnable.
SET @DifficultyAggroSpellID := 150101;
DELETE FROM `spell_dbc` WHERE `ID` = @DifficultyAggroSpellID;
INSERT INTO `spell_dbc` (`ID`, `Attributes`, `Effect_1`, `EffectAura_1`, `EffectMiscValue_1`, `Name_Lang_enUS`, `ProcChance`, `RangeIndex`, `EquippedItemClass`) VALUES
(@DifficultyAggroSpellID, 448, 6, 92, 0, 'Personal Difficulty - Aggro', 101, 1, -1);
