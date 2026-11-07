-- mod-bot-tactics: war-band notoriety (escalation of world-PvP war-bands against a real player).
-- One row per real player (guid = characters.guid). Written asynchronously by WarBands.cpp whenever the tier
-- changes (survived / killed / GM command), loaded once at server start. WarBands.cpp also runs this CREATE TABLE
-- IF NOT EXISTS itself at startup, so the table exists even if this file was not applied by the DB updater.
CREATE TABLE IF NOT EXISTS `mod_bot_tactics_warband_notoriety` (
  `guid` INT UNSIGNED NOT NULL COMMENT 'characters.guid (real player)',
  `tier` TINYINT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'notoriety tier 0..BotTactics.Warband.Notoriety.MaxTier',
  `survived` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'engaged war-band hunts survived',
  `deaths` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'times killed by a hunting war-band',
  `updated_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`guid`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
