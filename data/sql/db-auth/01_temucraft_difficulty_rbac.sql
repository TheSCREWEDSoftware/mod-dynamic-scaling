-- mod-dynamic-scaling: the .temucraft difficulty commands as RBAC permissions 104401-104449. Re-runnable.
-- The player commands (show, set within the server's limits, reset, vote, preview) are linked to the player roles
-- 195 and 1010; reload is admin only (192, 1014). Grant or deny per account with .rbac account grant / deny.
DELETE FROM `rbac_linked_permissions` WHERE `linkedId` BETWEEN 104401 AND 104449;
DELETE FROM `rbac_permissions` WHERE `id` BETWEEN 104401 AND 104449;
INSERT INTO `rbac_permissions` (`id`, `name`) VALUES
(104401, 'Command: temucraft difficulty'),
(104402, 'Command: temucraft difficulty set'),
(104403, 'Command: temucraft difficulty reset'),
(104404, 'Command: temucraft difficulty vote'),
(104405, 'Command: temucraft difficulty preview'),
(104420, 'Command: temucraft difficulty reload');
INSERT INTO `rbac_linked_permissions` (`id`, `linkedId`) VALUES
(195, 104401), (1010, 104401),
(195, 104402), (1010, 104402),
(195, 104403), (1010, 104403),
(195, 104404), (1010, 104404),
(195, 104405), (1010, 104405),
(192, 104420), (1014, 104420);
