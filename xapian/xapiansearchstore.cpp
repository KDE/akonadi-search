/*
 * This file is part of the KDE Akonadi Search Project
 * SPDX-FileCopyrightText: 2013-2014 Vishesh Handa <me@vhanda.in>
 *
 * SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
 *
 */

#include "xapiansearchstore.h"

#include "query.h"
#include "xapianqueryparser.h"

#include "akonadi_search_xapian_debug.h"
#include <QList>
#include <QMap>
#include <limits>

using namespace Akonadi::Search;

XapianSearchStore::XapianSearchStore(QObject *parent)
    : SearchStore(parent)

{
}

XapianSearchStore::~XapianSearchStore()
{
    delete m_db;
}

void XapianSearchStore::setDbPath(const QString &path)
{
    QMutexLocker lock(&m_mutex);
    m_queryMap.clear();
    m_dbPath = path;

    delete m_db;
    m_db = nullptr;

    try {
        m_db = new Xapian::Database(m_dbPath.toStdString());
    } catch (const Xapian::DatabaseOpeningError &) {
        qCWarning(AKONADI_SEARCH_XAPIAN_LOG) << "Xapian Database does not exist at " << m_dbPath;
    } catch (const Xapian::DatabaseCorruptError &) {
        qCWarning(AKONADI_SEARCH_XAPIAN_LOG) << "Xapian Database corrupted at " << m_dbPath;
    } catch (...) {
        qCWarning(AKONADI_SEARCH_XAPIAN_LOG) << "Random exception, but we do not want to crash";
    }
}

QString XapianSearchStore::dbPath()
{
    QMutexLocker lock(&m_mutex);
    return m_dbPath;
}

Xapian::Query XapianSearchStore::toXapianQuery(Xapian::Query::op op, const QList<Term> &terms)
{
    Q_ASSERT_X(op == Xapian::Query::OP_AND || op == Xapian::Query::OP_OR, "XapianSearchStore::toXapianQuery", "The op must be AND / OR");

    QList<Xapian::Query> queries;
    queries.reserve(terms.size());

    for (const Term &term : terms) {
        const Xapian::Query q = toXapianQuery(term);
        queries << q;
    }

    return {op, queries.begin(), queries.end()};
}

static Xapian::Query negate(bool shouldNegate, const Xapian::Query &query)
{
    if (shouldNegate) {
        return Xapian::Query(Xapian::Query::OP_AND_NOT, Xapian::Query::MatchAll, query);
    }
    return query;
}

Xapian::Query XapianSearchStore::toXapianQuery(const Term &term)
{
    if (term.operation() == Term::And) {
        return negate(term.isNegated(), toXapianQuery(Xapian::Query::OP_AND, term.subTerms()));
    }
    if (term.operation() == Term::Or) {
        return negate(term.isNegated(), toXapianQuery(Xapian::Query::OP_OR, term.subTerms()));
    }

    return negate(term.isNegated(), constructQuery(term.property(), term.value(), term.comparator()));
}

Xapian::Query XapianSearchStore::andQuery(const Xapian::Query &a, const Xapian::Query &b)
{
    if (a.empty() && !b.empty()) {
        return b;
    }
    if (!a.empty() && b.empty()) {
        return a;
    }
    if (a.empty() && b.empty()) {
        return {};
    } else {
        return Xapian::Query(Xapian::Query::OP_AND, a, b);
    }
}

Xapian::Query XapianSearchStore::constructSearchQuery(const QString &str)
{
    XapianQueryParser parser;
    parser.setDatabase(m_db);
    return parser.parseQuery(str);
}

template<typename Result, typename Operation>
static Result withSnapshotRetry(Result failure, Operation operation)
{
    constexpr int maxAttempts = 3;
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        try {
            return operation(attempt);
        } catch (const Xapian::DatabaseModifiedError &) {
            continue;
        } catch (const Xapian::Error &) {
            return failure;
        }
    }
    qCWarning(AKONADI_SEARCH_XAPIAN_LOG) << "Database changed during all search attempts";
    return failure;
}

int XapianSearchStore::exec(const Query &query)
{
    return withSnapshotRetry(-1, [&](int) {
        QMutexLocker lock(&m_mutex);
        if (!m_db) {
            return -1;
        }
        m_db->reopen();
        const auto term = query.term();
        Xapian::Query xapQ = toXapianQuery(term);
        // The term was not properly converted. Lets abort. The properties
        // must not exist
        if (!term.empty() && xapQ.empty()) {
            qCDebug(AKONADI_SEARCH_XAPIAN_LOG) << term << "could not be processed. Aborting";
            return -1;
        }
        if (!query.searchString().isEmpty()) {
            QString str = query.searchString();

            Xapian::Query q = constructSearchQuery(str);
            xapQ = andQuery(xapQ, q);
        }
        xapQ = andQuery(xapQ, convertTypes(query.types()));
        xapQ = andQuery(xapQ, constructFilterQuery(query.yearFilter(), query.monthFilter(), query.dayFilter()));
        xapQ = applyCustomOptions(xapQ, query.customOptions());
        xapQ = finalizeQuery(xapQ);

        if (xapQ.empty()) {
            // Return all the results
            xapQ = Xapian::Query(std::string());
        }
        Xapian::Enquire enquire(*m_db);
        enquire.set_query(xapQ);

        if (query.sortingOption() == Query::SortNone) {
            enquire.set_weighting_scheme(Xapian::BoolWeight());
        }

        Result result;
        result.mset = enquire.get_mset(query.offset(), query.limit());
        result.it = result.mset.begin();

        auto next = [](int id) {
            return id == std::numeric_limits<int>::max() ? 1 : id + 1;
        };
        int id = m_nextId;
        while (m_queryMap.contains(id)) {
            id = next(id);
            if (id == m_nextId) {
                return -1;
            }
        }
        m_queryMap.insert(id, std::move(result));
        m_nextId = next(id);
        return id;
    });
}

void XapianSearchStore::close(int queryId)
{
    QMutexLocker lock(&m_mutex);
    m_queryMap.remove(queryId);
}

QByteArray XapianSearchStore::id(int queryId)
{
    QMutexLocker lock(&m_mutex);
    const Result res = m_queryMap.value(queryId);
    if (!res.lastId) {
        return {};
    }

    return serialize(idPrefix(), res.lastId);
}

QUrl XapianSearchStore::url(int queryId)
{
    QMutexLocker lock(&m_mutex);
    auto it = m_queryMap.find(queryId);
    if (it == m_queryMap.end()) {
        return {};
    }
    Result &res = it.value();

    if (!res.lastId) {
        return {};
    }

    if (!res.lastUrl.isEmpty()) {
        return res.lastUrl;
    }

    res.lastUrl = constructUrl(res.lastId);
    return res.lastUrl;
}

bool XapianSearchStore::next(int queryId)
{
    QMutexLocker lock(&m_mutex);
    auto it = m_queryMap.find(queryId);
    if (it == m_queryMap.end()) {
        return false;
    }
    Result &res = it.value();

    bool atEnd = (res.it == res.mset.end());
    if (atEnd) {
        res.lastId = 0;
        res.lastUrl.clear();
    } else {
        res.lastId = *res.it;
        res.lastUrl.clear();
        ++res.it;
    }

    return !atEnd;
}

Xapian::Document XapianSearchStore::docForQuery(int queryId)
{
    return withSnapshotRetry(Xapian::Document{}, [&](int attempt) {
        QMutexLocker lock(&m_mutex);
        const auto it = m_queryMap.constFind(queryId);
        if (!m_db || it == m_queryMap.cend() || !it->lastId) {
            return Xapian::Document{};
        }
        if (attempt > 0) {
            m_db->reopen();
        }
        return m_db->get_document(it->lastId);
    });
}

Xapian::Database *XapianSearchStore::xapianDb()
{
    return m_db;
}

Xapian::Query XapianSearchStore::constructFilterQuery(int year, int month, int day)
{
    Q_UNUSED(year)
    Q_UNUSED(month)
    Q_UNUSED(day)
    return {};
}

Xapian::Query XapianSearchStore::finalizeQuery(const Xapian::Query &query)
{
    return query;
}

Xapian::Query XapianSearchStore::applyCustomOptions(const Xapian::Query &q, const QVariantMap &options)
{
    Q_UNUSED(options)
    return q;
}

#include "moc_xapiansearchstore.cpp"
