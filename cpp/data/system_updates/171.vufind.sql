ALTER TABLE tuefind_rss_feeds ADD COLUMN active_article_lookup TINYINT(1) NOT NULL DEFAULT '1' AFTER active;

ALTER TABLE tuefind_rss_items ADD COLUMN og_image VARCHAR(1000) DEFAULT NULL AFTER insertion_time;
ALTER TABLE tuefind_rss_items ADD COLUMN og_description VARCHAR(10000) DEFAULT NULL AFTER og_image;
ALTER TABLE tuefind_rss_items ADD COLUMN article_lookup_time DATETIME DEFAULT NULL AFTER og_description;
