// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/albums.md (#819): how the Collections sheet reads mv_albums_call's answers (shapes from
// tests/test_album_abi.cpp), the requests it sends and where a move puts a row; the Mac's twin is
// CollectionsModelTests.swift. The verbs themselves are tested in tests/test_album_abi.cpp.
using System.Text.Json.Nodes;
using MediaViewer.Shared;

namespace MediaViewer.Chrome.Tests;

public class CollectionWordsTests
{
    [Fact]
    public void ListingReadsCollectionsAndRecentlyDeleted()
    {
        const string text = """
            {"albums":[{"id":"t1","name":"Lisbon","count":2,"cover":"/p/t2.jpg","kind":"trip","origin":"app","pinned":true},
            {"id":"a1","name":"Beach","count":1,"cover":"","kind":"album","pinned":false,"folder":"C:\\p\\Holiday","subfolders":true}],
            "deleted":[{"id":"d1","name":"Old","count":4}],"read_only":false}
            """;
        var (rows, deleted, readOnly) = CollectionWords.Listing(text);
        Assert.Equal(new[] { "t1", "a1" }, rows.Select(r => r.Id));
        Assert.True(rows[0].Pinned);
        Assert.Equal("2 items · Trip", rows[0].Detail);
        Assert.True(rows[1].Follows);
        Assert.Equal("1 item · Kept in step with Holiday", rows[1].Detail);
        Assert.Equal(new DeletedCollection("d1", "Old", 4), Assert.Single(deleted));
        Assert.False(readOnly);
        Assert.Empty(CollectionWords.Listing("{\"error\":\"MV_ERR_IO\"}").Rows);
        Assert.Empty(CollectionWords.Listing("not json").Rows);
    }

    [Fact]
    public void ItemsKeepMissingOnes()
    {
        const string text = """
            {"id":"a1","name":"Beach","items":[{"entry":"e1","path":"/p/a.jpg","name":"a.jpg","state":"here"},
            {"entry":"e2","path":"/p/b.jpg","name":"b.jpg","state":"missing"},
            {"entry":"e3","path":"/p/c.jpg","name":"","state":"moved"}],"missing":1}
            """;
        CollectionItems? got = CollectionWords.ItemsOf(text);
        Assert.NotNull(got);
        Assert.Equal(3, got!.Items.Count);
        Assert.True(got.Items[1].Missing);
        Assert.Equal("c.jpg", got.Items[2].Name);
        Assert.Equal(1, got.Missing);
        Assert.Null(CollectionWords.ItemsOf("{\"error\":\"MV_ERR_INVALID_ARG\"}"));
        Assert.Equal("Beach (1 missing)", CollectionWords.ListTitle("Beach", 1));
        Assert.Equal("MV_ERR_INVALID_ARG", CollectionWords.ErrorOf("{\"error\":\"MV_ERR_INVALID_ARG\"}"));
        Assert.Null(CollectionWords.ErrorOf("{}"));
    }

    [Fact]
    public void SuggestionsInEveryStateAndTheirAnswers()
    {
        Assert.Equal("unavailable", CollectionWords.Suggestions("{\"state\":\"unavailable\",\"suggestions\":[]}").State);
        Assert.Equal("computing", CollectionWords.Suggestions("{\"state\":\"computing\",\"suggestions\":[]}").State);
        Assert.Equal("unavailable", CollectionWords.Suggestions("").State);
        const string text = """
            {"state":"ready","suggestions":[{"id":"s1","kind":"trip","first":20260503,"last":20260507,"place":"38,-10",
            "people":[],"name":"Lisbon, 3–7 May 2026","reason":"42 photos","items":["/p/1.jpg","/p/2.jpg"],"count":2,
            "cover":1,"cover_path":"/p/2.jpg"}]}
            """;
        var (state, cards) = CollectionWords.Suggestions(text);
        Assert.Equal("ready", state);
        SuggestionCard card = Assert.Single(cards);
        Assert.Equal("/p/2.jpg", card.CoverPath);
        JsonNode keep = JsonNode.Parse(CollectionWords.Answer(card, keep: true, name: "  Lisbon  "))!;
        Assert.Equal("keep", (string?)keep["do"]);
        Assert.Equal("Lisbon", (string?)keep["suggestion"]!["name"]);
        Assert.Equal("38,-10", (string?)keep["suggestion"]!["place"]);
        Assert.Equal(2, keep["suggestion"]!["items"]!.AsArray().Count);
        JsonNode dismiss = JsonNode.Parse(CollectionWords.Answer(card, keep: false, name: "ignored"))!;
        Assert.Equal("dismiss", (string?)dismiss["do"]);
        Assert.Equal("Lisbon, 3–7 May 2026", (string?)dismiss["suggestion"]!["name"]);
    }

    [Fact]
    public void RequestsAndMoves()
    {
        Assert.Equal("{\"do\":\"pin\",\"id\":\"x\",\"pinned\":true}", CollectionWords.Request("pin", ("id", "x"), ("pinned", true)));
        Assert.Equal("{\"do\":\"add\",\"id\":\"x\",\"items\":[\"/a\",\"/b\"]}",
                     CollectionWords.Request("add", ("id", "x"), ("items", new[] { "/a", "/b" })));
        string[] ids = { "p1", "p2", "a", "b", "c" };
        Assert.Null(CollectionWords.Before(ids, 0, -1, 0, 2));
        Assert.Equal("a", CollectionWords.Before(ids, 0, 1, 0, 2));
        Assert.Null(CollectionWords.Before(ids, 1, 1, 0, 2));
        Assert.Null(CollectionWords.Before(ids, 2, -1, 2));
        Assert.Equal("a", CollectionWords.Before(ids, 3, -1, 2));
        Assert.Equal("", CollectionWords.Before(ids, 3, 1, 2));
        Assert.Null(CollectionWords.Before(ids, 4, 1, 2));
        Assert.Equal("Already in Beach", CollectionWords.Added(0, 1, "Beach"));
        Assert.Equal("Added 2 items to Beach", CollectionWords.Added(2, 3, "Beach"));
    }
}
