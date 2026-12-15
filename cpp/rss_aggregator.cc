/** \file   rss_aggregator.cc
 *  \brief  Downloads and aggregates RSS feeds.
 *  \author Dr. Johannes Ruscheinski (johannes.ruscheinski@uni-tuebingen.de)
 *
 *  \copyright 2018-2021 Universitätsbibliothek Tübingen.  All rights reserved.
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU Affero General Public License as
 *  published by the Free Software Foundation, either version 3 of the
 *  License, or (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Affero General Public License for more details.
 *
 *  You should have received a copy of the GNU Affero General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <cinttypes>
#include <cstring>
#include "Compiler.h"
#include "DbConnection.h"
#include "DbResultSet.h"
#include "DnsUtil.h"
#include "Downloader.h"
#include "EmailSender.h"
#include "FileUtil.h"
#include "HtmlParser.h"
#include "HtmlUtil.h"
#include "IniFile.h"
#include "RegexMatcher.h"
#include "SqlUtil.h"
#include "StringUtil.h"
#include "SyndicationFormat.h"
#include "UBTools.h"
#include "UrlUtil.h"
#include "XmlWriter.h"
#include "util.h"


namespace {


[[noreturn]] void Usage() {
    ::Usage(
        "email_address [--download-feeds [--use-web-proxy[=http://custom_proxy:port]]] [subsystem_type xml_output_path]*\n"
        "where subsystem_type must be one of {ixtheo,relbib,krimdok}");
}


// These must be in sync with the sizes in the vufind.rss_items table!
const size_t MAX_ITEM_ID_LENGTH(768);
const size_t MAX_ITEM_URL_LENGTH(1000);
const size_t MAX_ITEM_TITLE_LENGTH(1000);
const size_t MAX_SERIAL_NAME_LENGTH(200);
const int ERROR_DOWNLOAD(-10);
const int ERROR_PARSING(-11);


struct OpenGraphInfo {
    std::string description_;
    std::string image_;

    OpenGraphInfo(const std::string description, const std::string image): description_(description), image_(image) { }
};


struct HarvestedRSSItem {
    SyndicationFormat::Item item_;
    OpenGraphInfo open_graph_info_;
    std::string feed_title_;
    std::string feed_url_;

    HarvestedRSSItem(const SyndicationFormat::Item item, const OpenGraphInfo open_graph_info, const std::string feed_title,
                     const std::string feed_url)
        : item_(item), open_graph_info_(open_graph_info), feed_title_(feed_title), feed_url_(feed_url) { }
};


struct ChannelDesc {
    std::string title_;
    std::string link_;

public:
    ChannelDesc(const std::string &title, const std::string &link): title_(title), link_(link) { }
};


const std::map<std::string, ChannelDesc> subsystem_type_to_channel_desc_map = {
    { "relbib", ChannelDesc("RelBib Aggregator", "https://relbib.de/") },
    { "ixtheo", ChannelDesc("IxTheo Aggregator", "https://ixtheo.de/") },
    { "krimdok", ChannelDesc("KrimDok Aggregator", "https://krimdok.uni-tuebingen.de/") },
};


class HtmlOpenGraphParser : public HtmlParser {
    std::map<std::string, std::string> values_;

public:
    HtmlOpenGraphParser(const std::string &document, const std::string &http_header_charset)
        : HtmlParser(document, http_header_charset, HtmlParser::OPENING_TAG) { }
    virtual void notify(const HtmlParser::Chunk &chunk);

    std::map<std::string, std::string> getOpenGraphMetadata() { return values_; }
};


void HtmlOpenGraphParser::notify(const HtmlParser::Chunk &chunk) {
    if (chunk.type_ == HtmlParser::OPENING_TAG and chunk.text_ == "meta") {
        if (chunk.attribute_map_->contains("property") && chunk.attribute_map_->contains("content")) {
            const std::string property_id(chunk.attribute_map_->at("property"));
            if (StringUtil::StartsWith(property_id, "og:")) {
                values_[property_id] = chunk.attribute_map_->at("content");
            }
        }
    }
}


std::string GetChannelDescEntry(const std::string &subsystem_type, const std::string &entry) {
    const auto subsystem_type_and_channel_desc(subsystem_type_to_channel_desc_map.find(subsystem_type));
    if (subsystem_type_and_channel_desc == subsystem_type_to_channel_desc_map.cend())
        LOG_ERROR("unknown subsystem type \"" + subsystem_type + "\"!");

    if (entry == "title")
        return subsystem_type_and_channel_desc->second.title_;
    if (entry == "link")
        return subsystem_type_and_channel_desc->second.link_;
    LOG_ERROR("unknown entry name \"" + entry + "\"!");
}


void WriteRSSFeedXMLOutput(const std::string &subsystem_type, const std::vector<HarvestedRSSItem> &harvested_items,
                           XmlWriter * const xml_writer) {
    xml_writer->openTag("rss", { { "version", "2.0" }, { "xmlns:tuefind", "https://github.com/ubtue/tuefind" } });
    xml_writer->openTag("channel");
    xml_writer->writeTagsWithData("title", GetChannelDescEntry(subsystem_type, "title"));
    xml_writer->writeTagsWithData("link", GetChannelDescEntry(subsystem_type, "link"));
    xml_writer->writeTagsWithData("description", "RSS Aggregator");

    for (const auto &harvested_item : harvested_items) {
        xml_writer->openTag("item");

        const auto title(harvested_item.item_.getTitle());
        if (not title.empty())
            xml_writer->writeTagsWithData("title", harvested_item.item_.getTitle());

        xml_writer->writeTagsWithData("link", harvested_item.item_.getLink());

        if (!harvested_item.open_graph_info_.description_.empty())
            xml_writer->writeTagsWithData("description", harvested_item.open_graph_info_.description_);
        else {
            const auto description(HtmlUtil::ShortenText(harvested_item.item_.getDescription(), /*max_length = */ 500));
            if (not description.empty())
                xml_writer->writeTagsWithData("description", description);
        }

        xml_writer->writeTagsWithData("pubDate",
                                      TimeUtil::TimeTToString(harvested_item.item_.getPubDate(), TimeUtil::RFC822_FORMAT, TimeUtil::UTC));
        xml_writer->writeTagsWithData("guid", harvested_item.item_.getId());
        xml_writer->writeTagsWithData("tuefind:rss_title", harvested_item.feed_title_);
        xml_writer->writeTagsWithData("tuefind:rss_url", harvested_item.feed_url_);

        if (!harvested_item.open_graph_info_.image_.empty()) {
            xml_writer->addAttribute("url", harvested_item.open_graph_info_.image_);
            xml_writer->addAttribute("type", "image/jpeg");
            xml_writer->openTag("enclosure");
            xml_writer->closeTag("enclosure");
        }

        xml_writer->closeTag("item", /* suppress_indent */ false);
    }

    xml_writer->closeTag("channel");
    xml_writer->closeTag("rss");
}


// \return true if the item was new, else false.
bool ProcessRSSItem(const std::string &feed_id, const SyndicationFormat::Item &item, DbConnection * const db_connection) {
    const std::string item_id(item.getId());
    db_connection->queryOrDie("SELECT insertion_time FROM tuefind_rss_items WHERE item_id='" + db_connection->escapeString(item_id) + "'");
    const DbResultSet result_set(db_connection->getLastResultSet());
    if (not result_set.empty())
        return false;

    const std::string item_url(item.getLink());
    if (item_url.empty()) {
        LOG_WARNING("got an item w/o a URL, ID is \"" + item.getId() + "\"");
        return false;
    }

    db_connection->insertIntoTableOrDie("tuefind_rss_items",
                                        { { "rss_feeds_id", StringUtil::Truncate(MAX_SERIAL_NAME_LENGTH, feed_id) },
                                          { "item_id", StringUtil::Truncate(MAX_ITEM_ID_LENGTH, item_id) },
                                          { "item_url", StringUtil::Truncate(MAX_ITEM_URL_LENGTH, item_url) },
                                          { "item_title", StringUtil::Truncate(MAX_ITEM_TITLE_LENGTH, item.getTitle()) },
                                          { "item_description", item.getDescription() },
                                          { "pub_date", SqlUtil::TimeTToDatetime(item.getPubDate()) } },
                                        DbConnection::DuplicateKeyBehaviour::DKB_REPLACE);

    return true;
}


// "patterns_and_replacements" contains pairs of regex patterns and replacment strings separated by colons.
// Pairs are separated by semicolons.  In order to allow colons and semicolons in patterns and replacments
// we support backslash escaping.
void PerformDescriptionSubstitutions(const std::string &patterns_and_replacements, SyndicationFormat::Item * const item) {
    std::string pattern, replacement;
    bool in_pattern(true), escaped(false);
    for (const char ch : patterns_and_replacements + ";") {
        if (escaped) {
            escaped = false;
            if (in_pattern) {
                (ch == ':' or ch == ';') ? pattern += "" : pattern += "\\";
                pattern += ch;
            } else {
                (ch == ':' or ch == ';') ? replacement += "" : replacement += "\\";
                replacement += ch;
            }
        } else if (ch == ':')
            in_pattern = false;
        else if (ch == ';') {
            item->setDescription(RegexMatcher::ReplaceAll(pattern, item->getDescription(), replacement));
            pattern.clear(), replacement.clear();
            in_pattern = true;
        } else if (ch == '\\')
            escaped = true;
        else if (in_pattern)
            pattern += ch;
        else
            replacement += ch;
    }
}


// \return the number of new items or an error constant < 0 (see declarations above)
int ProcessFeed(const std::string &feed_id, const std::string &feed_name, const std::string &feed_url,
                const std::string &title_suppression_regex_str, const std::string &patterns_and_replacements,
                const std::string &strptime_format, Downloader * const downloader, DbConnection * const db_connection,
                const unsigned downloader_time_limit) {
    SyndicationFormat::AugmentParams augment_params;
    augment_params.strptime_format_ = strptime_format;

    const auto title_suppression_regex(
        title_suppression_regex_str.empty() ? nullptr : RegexMatcher::RegexMatcherFactoryOrDie(title_suppression_regex_str));

    unsigned new_item_count(0);
    if (not downloader->newUrl(feed_url, downloader_time_limit)) {
        LOG_WARNING(feed_name + " [" + feed_url + "]" + " - failed to download the feed: " + downloader->getLastErrorMessage());
        return ERROR_DOWNLOAD;
    } else {
        std::string error_message;
        std::unique_ptr<SyndicationFormat> syndication_format(
            SyndicationFormat::Factory(downloader->getMessageBody(), augment_params, &error_message));
        if (unlikely(syndication_format == nullptr)) {
            LOG_WARNING("failed to parse feed: " + error_message);
            return ERROR_PARSING;
        } else {
            for (auto &item : *syndication_format) {
                if (title_suppression_regex != nullptr and title_suppression_regex->matched(item.getTitle())) {
                    LOG_INFO("Suppressed item because of title: \"" + StringUtil::ShortenText(item.getTitle(), 40) + "\".");
                    continue; // Skip suppressed item.
                }
                if (not patterns_and_replacements.empty()) {
                    PerformDescriptionSubstitutions(patterns_and_replacements, &item);
                }
                if (ProcessRSSItem(feed_id, item, db_connection))
                    ++new_item_count;
            }
        }
    }

    return new_item_count;
}

const unsigned HARVEST_TIME_WINDOW(60); // days


struct FeedNameAndURL {
    std::string name_;
    std::string url_;

public:
    FeedNameAndURL() = default;
    FeedNameAndURL(const std::string &name, const std::string &url): name_(name), url_(url) { }
};


size_t SelectItems(const std::string &subsystem_type, DbConnection * const db_connection,
                   std::vector<HarvestedRSSItem> * const harvested_items) {
    db_connection->queryOrDie("SELECT id,feed_name,feed_url FROM tuefind_rss_feeds WHERE FIND_IN_SET('" + subsystem_type
                              + "', subsystem_types) > 0 AND type = 'news' AND active = '1'");
    DbResultSet feeds_result_set(db_connection->getLastResultSet());
    std::unordered_map<std::string, FeedNameAndURL> feed_ids_to_names_and_urls_map;
    while (const auto row = feeds_result_set.getNextRow())
        feed_ids_to_names_and_urls_map[row["id"]] = FeedNameAndURL(row["feed_name"], row["feed_url"]);

    const std::string CUTOFF_DATETIME(SqlUtil::TimeTToDatetime(std::time(nullptr) - HARVEST_TIME_WINDOW * 86400));
    for (const auto &[feed_id, feed_name_and_url] : feed_ids_to_names_and_urls_map) {
        db_connection->queryOrDie(
            "SELECT item_title,item_description,item_url,item_id,pub_date,og_image,og_description FROM tuefind_rss_items "
            "WHERE pub_date >= '"
            + CUTOFF_DATETIME + "' AND rss_feeds_id = " + feed_id + " ORDER BY pub_date DESC");
        DbResultSet result_set(db_connection->getLastResultSet());
        while (const DbRow row = result_set.getNextRow())
            harvested_items->emplace_back(SyndicationFormat::Item(row["item_title"], row["item_description"], row["item_url"],
                                                                  row["item_id"], SqlUtil::DatetimeToTimeT(row["pub_date"])),
                                          OpenGraphInfo(row["og_description"], row["og_image"]), feed_name_and_url.name_,
                                          feed_name_and_url.url_);
    }

    return harvested_items->size();
}


constexpr unsigned DEFAULT_XML_INDENT_AMOUNT = 2;
constexpr unsigned SECONDS_TO_MILLISECONDS = 1000;


int ProcessFeeds(DbConnection * const db_connection, Downloader * const downloader) {
    unsigned number_feeds_with_error = 0;
    db_connection->queryOrDie("SELECT * FROM tuefind_rss_feeds WHERE active = '1'");
    auto result_set(db_connection->getLastResultSet());
    while (const auto row = result_set.getNextRow()) {
        LOG_INFO("Processing feed \"" + row["feed_name"] + "\".");
        const int new_item_count(ProcessFeed(row["id"], row["feed_name"], row["feed_url"], row.getValue("title_suppression_regex"),
                                             row.getValue("descriptions_and_substitutions"), row.getValue("strptime_format"), downloader,
                                             db_connection,
                                             StringUtil::ToUnsigned(row["downloader_time_limit"]) * SECONDS_TO_MILLISECONDS));
        if (new_item_count < 0)
            ++number_feeds_with_error;
        else
            LOG_INFO("Downloaded " + std::to_string(new_item_count) + " new items.");
    }

    return number_feeds_with_error;
}

int ProcessArticles(DbConnection * const db_connection, Downloader * const downloader) {
    unsigned number_articles_with_error = 0;

    LOG_INFO("Get list of articles to download directly for further analysis...");
    db_connection->queryOrDie(
        "SELECT * FROM tuefind_rss_items LEFT JOIN tuefind_rss_feeds ON tuefind_rss_items.rss_feeds_id = tuefind_rss_feeds.id "
        // Only if feed as whole is active and also the per-article lookup is active
        "WHERE tuefind_rss_feeds.active = '1' AND tuefind_rss_feeds.active_article_lookup = '1' "
        // Only if lookup has not been processed yet
        "AND tuefind_rss_items.article_lookup_time IS NULL "
        // Only go back 30 days, the very old ones in our DB are maybe no longer available
        "AND tuefind_rss_items.pub_date >= NOW() - INTERVAL 30 DAY "
        // Process the newest ones first, because theyre top of the list in our interface
        "ORDER BY tuefind_rss_items.pub_date DESC");

    // UPDATE queries will be executed at the end so the result set from the SELECT will persist during iteration
    std::vector<std::string> queriesToExecute;

    auto result_set(db_connection->getLastResultSet());
    while (const auto row = result_set.getNextRow()) {
        LOG_INFO("Processing article lookup for " + row["item_url"] + ".");
        if (not downloader->newUrl(row["item_url"])) {
            LOG_WARNING("Failed to download the article \"" + row["item_url"] + "\": " + downloader->getLastErrorMessage());
            ++number_articles_with_error;
            continue;
        }

        // Parse HTML Meta Attributes
        // Example: http://gemmsproject.blogspot.com/2020/08/evil-angels-among-us-sermons-and-salem.html
        LOG_DEBUG("Parsing OpenGraph Metadata for " + row["item_url"]);
        HtmlOpenGraphParser parser(downloader->getMessageBody(), "UTF-8");
        parser.parse();
        const auto metadata(parser.getOpenGraphMetadata());
        std::string query("UPDATE tuefind_rss_items SET ");
        if (metadata.contains("og:image")) {
            query += "og_image='" + db_connection->escapeString(metadata.at("og:image")) + "', ";
        }
        if (metadata.contains("og:description")) {
            query += "og_description='" + db_connection->escapeString(metadata.at("og:description")) + "', ";
        }
        query += " article_lookup_time = NOW() WHERE id=" + row["id"] + ";";

        queriesToExecute.emplace_back(query);
    }

    // Execute UPDATE statements
    for (const auto &query : queriesToExecute) {
        db_connection->queryOrDie(query);
    }

    return number_articles_with_error;
}


void GenerateSubsystemSpecificXML(const std::string &subsystem_type, const std::string &xml_output_filename,
                                  DbConnection * const db_connection) {
    std::vector<HarvestedRSSItem> harvested_items;

    const auto feed_item_count = SelectItems(subsystem_type, db_connection, &harvested_items);

    XmlWriter xml_writer(FileUtil::OpenOutputFileOrDie(xml_output_filename).release(), XmlWriter::WriteTheXmlDeclaration,
                         DEFAULT_XML_INDENT_AMOUNT);
    WriteRSSFeedXMLOutput(subsystem_type, harvested_items, &xml_writer);

    LOG_INFO("Created our feed with " + std::to_string(feed_item_count) + " items from the last " + std::to_string(HARVEST_TIME_WINDOW)
             + " days.");
}


} // unnamed namespace


int Main(int argc, char *argv[]) {
    if (argc < 3)
        Usage();

    Downloader::Params params;
    // first argument is email address, get and remove it from argv
    const std::string email_address(argv[1]);
    --argc, ++argv;

    bool download_feeds = false;

    // check for optional --download-feeds and --use-web-proxy flags
    if (std::strcmp(argv[1], "--download-feeds") == 0) {
        download_feeds = true;
        --argc, ++argv;
        if (argc > 1) {
            const std::string proxy_prefix = "--use-web-proxy";
            if (StringUtil::StartsWith(argv[1], proxy_prefix)) {
                std::string proxy_arg(argv[1]);
                proxy_arg.erase(0, proxy_prefix.length());
                if (proxy_arg.empty())
                    params.proxy_host_and_port_ = UBTools::GetUBWebProxyURL();
                else if (proxy_arg.length() > 0 and proxy_arg[0] != '=')
                    Usage();
                else {
                    proxy_arg.erase(0, 1);
                    if (UrlUtil::IsValidWebUrl(proxy_arg))
                        params.proxy_host_and_port_ = proxy_arg;
                    else
                        Usage();
                }

                params.ignore_ssl_certificates_ = true;
                --argc, ++argv;
            }
        }
    }

    Downloader downloader(params);

    /*
      Now, argc must be odd: program_name [subsystem_type xml_output_path]*
    */
    if (argc % 2 != 1) {
        Usage();
    }

    // parse subsystem_type and xml_output_path pairs
    std::vector<std::pair<std::string, std::string>> subsystem_type_and_output_path_vector;
    for (int i = 1; i < argc; i += 2) {
        const std::string subsystem_type(argv[i]);
        const std::string xml_output_path(argv[i + 1]);
        subsystem_type_and_output_path_vector.emplace_back(subsystem_type, xml_output_path);
    }
    bool mismatched_types = false;
    std::vector<std::string> mismatched_types_list;

    // check that all subsystem types are valid
    for (const auto &pair : subsystem_type_and_output_path_vector) {
        const std::string &subsystem_type = pair.first;
        if (subsystem_type != "ixtheo" and subsystem_type != "relbib" and subsystem_type != "krimdok") {
            mismatched_types_list.push_back(subsystem_type);
            mismatched_types = true;
        }
    }
    const auto program_basename(FileUtil::GetBasename(::progname));
    // report mismatched types
    if (mismatched_types) {
        const auto str_error("Subsystem_type must be one of {ixtheo,relbib,krimdok}! Mismatched types: "
                             + StringUtil::Join(mismatched_types_list, ", "));
        const auto subject(program_basename + " on " + DnsUtil::GetHostname());
        LOG_WARNING(str_error);

        if (!(EmailSender::SimplerSendEmail("no_reply@ub.uni-tuebingen.de", { email_address }, subject, str_error, EmailSender::VERY_HIGH)
              < 299))
        {
            LOG_ERROR("Failed to send an email error report!");
        }
        return EXIT_FAILURE;
    }


    auto db_connection(DbConnection::VuFindMySQLFactory());
    int number_feeds_with_error = 0;
    int number_articles_with_error = 0;

    try {
        if (download_feeds) {
            number_feeds_with_error = ProcessFeeds(&db_connection, &downloader);
            number_articles_with_error = ProcessArticles(&db_connection, &downloader);
        }

        if (!subsystem_type_and_output_path_vector.empty()) {
            for (const auto &pair : subsystem_type_and_output_path_vector) {
                // generate XML output for each subsystem type
                GenerateSubsystemSpecificXML(pair.first, pair.second, &db_connection);
            }
        }

        if (number_feeds_with_error > 0 or number_articles_with_error > 0) {
            const auto subject(program_basename + " on " + DnsUtil::GetHostname());
            std::string message_body("Number of feeds that could not be downloaded: " + std::to_string(number_feeds_with_error) + "\n");
            message_body += "Number of articles that could not be downloaded: " + std::to_string(number_articles_with_error);
            if (EmailSender::SimplerSendEmail("no_reply@ub.uni-tuebingen.de", { email_address }, subject, message_body,
                                              EmailSender::VERY_HIGH)
                < 299)
            {
                return EXIT_FAILURE;
            } else {
                LOG_ERROR("Failed to send an email error report!");
            }
        }

        return EXIT_SUCCESS;
    } catch (const std::runtime_error &x) {
        const auto subject(program_basename + " failed on " + DnsUtil::GetHostname());
        const auto message_body("Caught exception: " + std::string(x.what()));
        if (EmailSender::SimplerSendEmail("no_reply@ub.uni-tuebingen.de", { email_address }, subject, message_body, EmailSender::VERY_HIGH)
            < 299)
        {
            return EXIT_FAILURE;
        } else {
            LOG_ERROR("Failed to send an email error report!");
        }
    }
}
