-- mod-dynamic-scaling: personal levelling difficulty (.temucraft difficulty). Re-runnable.
-- One row per changed setting. scope 0: owner = characters.guid; scope 1: owner = account id
-- (Temucraft.Difficulty.Storage). No row = the server's default (Temucraft.Difficulty.<key>.Default).
CREATE TABLE IF NOT EXISTS `mod_temucraft_difficulty` (
    `scope` TINYINT UNSIGNED NOT NULL DEFAULT 0 COMMENT '0 character, 1 account',
    `owner` INT UNSIGNED NOT NULL COMMENT 'characters.guid or account id',
    `setting` VARCHAR(40) NOT NULL COMMENT 'aggro, leash, damage[.elite|.rare|.rareelite|.worldboss], spelldamage[...], hp[...]',
    `value` FLOAT NOT NULL,
    PRIMARY KEY (`scope`, `owner`, `setting`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-dynamic-scaling: personal difficulty settings';
