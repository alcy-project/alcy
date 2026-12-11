// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ssg/urls.h"

#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "ssg/catalog.h"

namespace {

ssg::Catalog two_languages() {
  ssg::Catalog catalog;
  catalog.languages = {"en", "ja"};
  catalog.default_language = "en";
  return catalog;
}

}  // namespace

TEST_CASE("a directory index is served at its directory") {
  CHECK(ssg::canonical_url("guide/") == std::string(ssg::SITE_URL) + "guide/");
  CHECK(ssg::canonical_url("guide/index.html") ==
        std::string(ssg::SITE_URL) + "guide/");
  CHECK(ssg::canonical_url("index.html") == std::string(ssg::SITE_URL));
  CHECK(ssg::canonical_url("guide/x.html") ==
        std::string(ssg::SITE_URL) + "guide/x.html");
}

TEST_CASE("page links name the page in every language tree") {
  const ssg::Catalog catalog = two_languages();
  const std::string links = ssg::page_links(catalog, "en", "guide/x.html");
  CHECK(links.find("<link rel=\"canonical\" href=\"" +
                   std::string(ssg::SITE_URL) + "guide/x.html\" />") !=
        std::string::npos);
  CHECK(links.find("hreflang=\"en\"") != std::string::npos);
  CHECK(links.find("hreflang=\"ja\"") != std::string::npos);
  CHECK(links.find(std::string(ssg::SITE_URL) + "ja/guide/x.html") !=
        std::string::npos);

  const std::string japanese = ssg::page_links(catalog, "ja", "guide/x.html");
  CHECK(japanese.find(std::string(ssg::SITE_URL) + "ja/guide/x.html") !=
        std::string::npos);
}

TEST_CASE("the social card escapes its title and description") {
  const std::string meta =
      ssg::social_meta("A <B>", "desc & more", "guide/x.html");
  CHECK(meta.find("og:title\" content=\"A &lt;B&gt;\"") != std::string::npos);
  CHECK(meta.find("og:description\" content=\"desc &amp; more\"") !=
        std::string::npos);
  CHECK(meta.find("og:url\" content=\"" + std::string(ssg::SITE_URL) +
                  "guide/x.html\"") != std::string::npos);
  CHECK(meta.find("og:image\" content=\"" + std::string(ssg::OG_IMAGE) +
                  "\"") != std::string::npos);
}

TEST_CASE("speculation rules cover the guide and reference trees") {
  const std::string rules = ssg::speculation_rules();
  CHECK(rules.starts_with("<script type=\"speculationrules\">"));
  CHECK(rules.find("/alcy/guide/**") != std::string::npos);
  CHECK(rules.find("/alcy/reference/**") != std::string::npos);
}

TEST_CASE("a page addresses itself in another tree relatively") {
  const ssg::Catalog catalog = two_languages();
  CHECK(ssg::language_href(catalog, "guide/x.html", "ja", "guide/x.html") ==
        "../ja/guide/x.html");
  CHECK(ssg::language_href(catalog, "guide/x.html", "en", "guide/x.html") ==
        "x.html");
  CHECK(ssg::language_href(catalog, "index.html", "ja", "guide/x.html") ==
        "ja/guide/x.html");
}

TEST_CASE("the catalog import map resolves against the page") {
  CHECK(ssg::catalog_map("", "en").find("./shared/i18n.en.js") !=
        std::string::npos);
  CHECK(ssg::catalog_map("../../", "ja").find("../../shared/i18n.ja.js") !=
        std::string::npos);
  CHECK(ssg::catalog_map("", "en").find("alcy:i18n") != std::string::npos);
}
