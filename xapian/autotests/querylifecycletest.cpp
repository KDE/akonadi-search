/*
 * SPDX-FileCopyrightText: 2026 Till Adam <adam@kde.org>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "../xapiansearchstore.h"
#include "core/query.h"

#include <QTemporaryDir>
#include <QTest>
#include <functional>
#include <limits>

using namespace Qt::Literals::StringLiterals;

namespace Akonadi::Search
{
// Derive from PostingSource directly. The subclasses in Xapian 2 no longer call init().
class FaultSource final : public Xapian::PostingSource
{
public:
    explicit FaultSource(int &calls)
        : count(calls)
    {
    }
    FaultSource *clone() const override
    {
        return new FaultSource(count);
    }
    void init(const Xapian::Database &) override
    {
        ++count;
        throw Xapian::DatabaseModifiedError("match");
    }
    Xapian::doccount get_termfreq_min() const override
    {
        return 0;
    }
    Xapian::doccount get_termfreq_est() const override
    {
        return 1;
    }
    Xapian::doccount get_termfreq_max() const override
    {
        return 1;
    }
    void next(double) override
    {
    }
    bool at_end() const override
    {
        return true;
    }
    Xapian::docid get_docid() const override
    {
        return 0;
    }

private:
    int &count;
};

class TestStore final : public XapianSearchStore
{
public:
    int builds = 0;
    int matches = 0;
    int buildFailures = 0;
    int matchFailures = 0;
    std::function<void()> commit;
    QStringList types() override
    {
        return {u"Lifecycle"_s};
    }
    QByteArray idPrefix() override
    {
        return "test";
    }
    QUrl constructUrl(const Xapian::docid &id) override
    {
        return QUrl(u"test:%1"_s.arg(id));
    }
    Xapian::Query convertTypes(const QStringList &) override
    {
        return {};
    }
    Xapian::Query constructQuery(const QString &, const QVariant &value, Term::Comparator) override
    {
        ++builds;
        if (buildFailures > 0) {
            --buildFailures;
            if (commit)
                commit();
            throw Xapian::DatabaseModifiedError("build");
        }
        if (matchFailures > 0) {
            --matchFailures;
            FaultSource source(matches);
            return Xapian::Query(&source);
        }
        return Xapian::Query(value.toString().toStdString());
    }
};

class QueryLifecycleTest : public QObject
{
    Q_OBJECT
    QTemporaryDir tmp;
    TestStore *store = new TestStore;
    Query query{Term(u"key"_s, u"known"_s)};
private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(tmp.isValid());
        Xapian::WritableDatabase db(tmp.path().toStdString(), Xapian::DB_CREATE);
        Xapian::Document doc;
        doc.add_term("known");
        db.add_document(doc);
        db.commit();
        store->setDbPath(tmp.path());
        SearchStore::overrideSearchStores({store});
        query.setType(u"Lifecycle"_s);
    }
    void init()
    {
        store->builds = store->matches = store->buildFailures = store->matchFailures = 0;
        store->commit = {};
    }
    void constructionLimit()
    {
        store->buildFailures = 4;
        auto failed = query.exec();
        QCOMPARE(store->builds, 3);
        QVERIFY(!failed.isValid());
        QVERIFY(!failed.next());
        store->buildFailures = 0;
        auto recovered = query.exec();
        QVERIFY(recovered.isValid());
        QVERIFY(recovered.next());
        QCOMPARE(recovered.id(), QByteArray("test:1"));
    }
    void matchingRetry()
    {
        const auto before = store->m_queryMap.size();
        const int next = store->m_nextId;
        store->matchFailures = 2;
        {
            auto result = query.exec();
            QCOMPARE(store->matches, 2);
            QCOMPARE(store->builds, 3);
            QVERIFY(result.next());
            QCOMPARE(store->m_queryMap.size(), before + 1);
            QCOMPARE(store->m_nextId, next + 1);
        }
        QCOMPARE(store->m_queryMap.size(), before);
    }
    void matchingExhausted()
    {
        auto held = query.exec();
        const auto before = store->m_queryMap.size();
        const int next = store->m_nextId;
        store->matchFailures = 4;
        const int id = store->exec(query);
        QCOMPARE(store->matches, 3);
        QCOMPARE(id, -1);
        QCOMPARE(store->m_queryMap.size(), before);
        QCOMPARE(store->m_nextId, next);
        QVERIFY(held.next());
        QCOMPARE(held.id(), QByteArray("test:1"));
    }
    void closedHandle()
    {
        int id = store->exec(query);
        QVERIFY(id > 0);
        store->close(id);
        const auto before = store->m_queryMap.size();
        QVERIFY(!store->next(id));
        QCOMPARE(store->m_queryMap.size(), before);
        QVERIFY(store->url(id).isEmpty());
        QCOMPARE(store->m_queryMap.size(), before);
    }
    void handleWrap()
    {
        store->m_nextId = 1;
        const int held = store->exec(query);
        QCOMPARE(held, 1);
        store->m_nextId = std::numeric_limits<int>::max();
        const int last = store->exec(query);
        QCOMPARE(last, std::numeric_limits<int>::max());
        const int wrapped = store->exec(query);
        QCOMPARE(wrapped, 2);
        QVERIFY(store->next(held));
        store->close(held);
        store->close(last);
        store->close(wrapped);
    }
    void switchDatabase()
    {
        const int held = store->exec(query);
        QVERIFY(held > 0);
        QTemporaryDir other;
        QVERIFY(other.isValid());
        {
            Xapian::WritableDatabase db(other.path().toStdString(), Xapian::DB_CREATE);
            db.commit();
        }
        store->setDbPath(other.path());
        const bool stale = store->next(held);
        store->setDbPath(tmp.path());
        QVERIFY(!stale);
    }
    void changedSnapshot()
    {
        Query later(Term(u"key"_s, u"later"_s));
        later.setType(u"Lifecycle"_s);
        auto empty = later.exec();
        QVERIFY(empty.isValid());
        QVERIFY(!empty.next());
        store->buildFailures = 1;
        store->commit = [this] {
            Xapian::WritableDatabase db(tmp.path().toStdString(), Xapian::DB_OPEN);
            Xapian::Document doc;
            doc.add_term("later");
            db.replace_document(2, doc);
            db.commit();
        };
        auto result = later.exec();
        QVERIFY(result.next());
        QCOMPARE(result.id(), QByteArray("test:2"));
    }
};
}
using namespace Akonadi::Search;
QTEST_GUILESS_MAIN(QueryLifecycleTest)
#include "querylifecycletest.moc"
