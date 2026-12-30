#include "keefi/ReportGrouping.h"

#include "keefi/AssetValuation.h"
#include "keefi/TradingTypes.h"

#include <QHash>
#include <QRegularExpression>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

namespace keefi::report {
namespace {
// The first read may find a position that is already open, and a statement may
// lack fills. Neither is told anywhere. But a close is settled against the
// average entry price, so the amount it realized shows whether the known fills
// are all there is. Every explanation is followed until a fill contradicts it,
// and the one that assumes the least is taken at the end. An explanation costs:
constexpr int Missing = 1000;   // Fills are missing. Only if nothing else fits.
constexpr int Resized = 1010;   // The contract has another size from now on. One amount does not prove it.
constexpr int Held = 20;        // A position was open before the first fill.
constexpr int Average = 5;      // Only its unknown average explains the amount.
constexpr int SamePrice = 10;   // Its average is that of the known fills.
constexpr int Coincidence = 50; // Its average is just the price of this fill.
constexpr int Repeated = 1;     // The known fills alone explain another amount.
constexpr int OtherSize = 1030; // They would, if the contract had another size. Chance hardly does that.
constexpr int OnceMore = 3;     // They did before.
constexpr int Larger = 2;       // More of it was open than the fills show.
constexpr int Surplus = 10;     // Less of it was open. The fill that closed it opened the rest.
constexpr int Unproved = 40;    // Fills are missing after a turn that no amount shows.
constexpr int Unlikely = 40;    // An opening lists an amount that its ledger does not confirm. Until all is closed.
constexpr int Disagrees = Held + Average + Larger + 1;     // An amount and its prices. Worse than a position before.
constexpr int FeesAsLosses = Held + Average + Coincidence; // Openings are listed with their fee as a loss.
constexpr int Kept = 16;                                   // Explanations at a time.

constexpr double Unlimited = std::numeric_limits<double>::infinity();
constexpr double Rounding = 1e-5;     // Of an average price, compared to the price.
constexpr double SmallestUnit = 2e-8; // Of an amount that an exchange reports.
// A fee tells roughly how large a contract is. It is this part of its value.
constexpr double LowestFee = 1e-5, HighestFee = 2e-3;

// Quantities are counted in their last digit. Very long ones are not exact.
bool exceeds(double a, double b) {
    return a > b * (1 + 1e-10) + 0.5;
}
enum class Told { Unknown, Nothing, Amount };
struct Row {
    int side = 1;
    Told told = Told::Unknown;
    bool stated = false;    // From a file. Exchanges name the type of their own records.
    bool reliable = false;  // The amount itself can be compared.
    bool feeOnly = false;   // A loss just as large as the fee.
    bool grossFees = false; // The amount may still contain a fee.
    double quantity = 0, value = 0, amount = 0, fee = 0;
    double room = Rounding; // What rounding the price may hide.
};
// The known part of a position since it was opened. A statement is compared as
// a whole: it may close against the first lot or against the average.
struct Run {
    double in = 0, quantity = 0, out = 0, amount = 0, fees = 0, exitFees = 0, low = 0, high = 0;
    int closes = 0;
};
// OKX counts in contracts, whose size is a power of ten.
constexpr int SizeCount = 12;
// The side that opens each leg. A one-way position has none.
constexpr std::array<int, 3> LegSides{0, 1, -1};
struct World {
    int cost = 0, side = 0;
    bool older = false; // Something of unknown quantity is open as well.
    bool larger = false, unproved = false, losses = false;
    double olderMost = Unlimited; // It cannot be more than this.
    double open = 0, worth = 0;   // Of the known fills.
    int doubts = 0;               // What the unlikely openings among them cost.
    quint16 sizes = 0;
    // Where the average of the older position can be, for each size.
    std::array<double, SizeCount> least{}, most{};
    Run run;
    size_t added = 0; // Fills that opened something since the last close.
    double rest = 0;  // What the last fill opened after it closed something older.
    int gap = -1;     // Fills are missing before this one, as the last one shows.
    quint8 from = 0, role = 0;

    double average() const { return worth / open; }
    void clear() {
        open = worth = 0;
        doubts = 0;
        run = {};
    }
    void enter(const Row& r, double quantity) {
        if (open == 0) {
            clear();
            run.low = run.high = r.value;
        }
        side = r.side;
        open += quantity;
        worth += quantity * r.value;
        run.in += quantity * r.value;
        run.quantity += quantity;
        run.low = std::min(run.low, r.value);
        run.high = std::max(run.high, r.value);
        run.fees += r.fee * quantity / r.quantity;
    }
    void leave(const Row& r, double quantity) {
        if (!exceeds(open, quantity)) {
            clear();
            return;
        }
        const double fee = r.fee * quantity / r.quantity;
        worth *= (open - quantity) / open;
        open -= quantity;
        run.out += quantity * r.value;
        run.amount += losses && r.feeOnly ? 0 : r.amount;
        run.exitFees += fee;
        run.fees += fee;
        ++run.closes;
    }
};
enum Role : quint8 {
    Missed = 1,
    Earlier = 2,
    Turned = 4,  // No amount proves the turn.
    Chained = 8, // Nor one before it.
    Doubted = 16 // Fills are missing, and no turn before them was proved.
};

bool matches(double a, double b) {
    return a == b || std::abs(a - b) <= 1e-9 * std::max(std::abs(a), std::abs(b));
}
bool matches(const Run& a, const Run& b) {
    return a.closes == b.closes && matches(a.in, b.in) && matches(a.out, b.out) && matches(a.amount, b.amount) &&
           matches(a.fees, b.fees) && matches(a.exitFees, b.exitFees) && matches(a.low, b.low) &&
           matches(a.high, b.high);
}
// How well a size of the contract explains the closes.
struct Votes {
    int explained = 0, against = 0, closes = 0;
    int refused = 0; // Turns, which may have closed something older as well.
    bool plain = false;

    int balance() const { return explained - against - refused; }
};
// How large a contract is, as far as the closes of a statement tell.
struct Contract {
    bool measured = false;     // They agree on it.
    bool certain = false;      // Not just because of one close that turned the position.
    std::vector<double> sizes; // Empty if they agree on none, such as amounts in another currency.
};

class Explainer {
  public:
    // `unit` is the last digit of a quantity, `amountDigit` that of an amount,
    // `highest` the highest price.
    Explainer(double unit, double amountDigit, bool inverse, double highest)
        : unit_(unit),
          amountDigit_(amountDigit),
          direction_(inverse ? -1 : 1),
          least_(unit),
          most_(unit * std::max(100., inverse ? 1000 : 100000 / highest)) {
        for (int i = 0; i < SizeCount; ++i)
            sizes_[i] = unit * std::pow(10, inverse ? i : i - 4);
        candidates_ = inverse ? 0x1f : 0xfff;
        likely_ = 0;
        for (int i = 0; i < SizeCount; ++i) // A contract is worth some dollars up to a few thousand.
            likely_ |= quint16((inverse ? i < 4 : std::pow(10, i - 4) * highest < 10000) << i);
    }
    // Binance counts its dollar futures in units of the asset, not in contracts.
    void countUnits() {
        candidates_ = likely_ = 1 << 4;
        contracts_.fill({true, true, {unit_}});
    }
    // The size of a contract is the one that most closes of a statement agree on.
    void measure(const std::array<std::vector<Row>, 3>& legs, bool maybeLosses) {
        double fees = 0, traded = 0;
        for (const auto& rows : legs)
            for (const auto& r : rows)
                if (r.fee > 0) {
                    fees += r.fee;
                    traded += r.quantity * r.value;
                }
        if (fees > 0) {
            const double least = fees / traded / HighestFee, most = fees / traded / LowestFee;
            single_ = least < unit_ && most > unit_;
            least_ = std::min(unit_, least);
            most_ = std::max(100 * unit_, most);
        }
        std::vector<double> sizes;
        for (int power = -4; power <= 7; ++power)
            for (const double step : {1., 1.25, 2., 2.5, 4.2, 5., 6.25})
                if (const double size = unit_ * step * std::pow(10, power); fees == 0 || size > least_ * 0.99)
                    sizes.push_back(size);
        for (int losses = 0; losses <= int(maybeLosses); ++losses) {
            auto& contract = contracts_[losses];
            std::vector<Votes> votes(sizes.size());
            for (size_t i = 0; i < sizes.size(); ++i)
                for (size_t leg = 0; leg < legs.size(); ++leg)
                    vote(legs[leg], LegSides[leg], losses, sizes[i], votes[i]);
            const auto best = *std::max_element(
                votes.begin(), votes.end(), [](const Votes& a, const Votes& b) { return a.balance() < b.balance(); });
            contract.measured = best.explained > 0 && best.explained >= best.against;
            for (size_t i = 0; i < sizes.size(); ++i) {
                if (contract.measured && votes[i].balance() == best.balance()) {
                    contract.sizes.push_back(sizes[i]);
                    contract.certain |= votes[i].closes > 1 || votes[i].plain;
                } else if (!best.explained && !best.against) // Nothing tells one.
                    contract.sizes.push_back(sizes[i]);
            }
        }
    }
    // `leg` is the side that opens the leg of a hedge, 0 for a one-way position.
    struct Step {
        bool missed = false, earlier = false, doubted = false, feeOnly = false;
        double rest = 0;
    };
    std::vector<Step> explain(const std::vector<Row>& rows, int leg, bool maybeLosses) {
        leg_ = leg;
        undecided_ = maybeLosses;
        stated_ = std::any_of(rows.begin(), rows.end(), [](const Row& r) { return r.stated; });
        worlds_.clear();
        links_.clear();
        rests_.clear();
        gaps_.clear();
        links_.reserve(rows.size() * Kept);
        for (int losses = 0; losses <= int(maybeLosses); ++losses) {
            World flat;
            flat.losses = losses;
            flat.cost = losses ? FeesAsLosses : 0;
            flat.sizes = candidates_;
            worlds_.push_back(flat);
            for (const int side : {1, -1}) {
                if (leg && side != leg)
                    continue;
                auto older = flat;
                older.cost += Held;
                older.older = true;
                older.side = side;
                older.most.fill(Unlimited);
                worlds_.push_back(older);
            }
        }
        for (size_t i = 0; i < rows.size(); ++i)
            step(rows, i);
        std::vector<Step> steps(rows.size());
        size_t at = 0;
        int gap = -1;
        bool doubted = false, before = false;
        const bool losses = worlds_.front().losses;
        for (size_t i = rows.size(); i-- > 0;) {
            const auto place = i * Kept + at;
            const auto& link = links_[place];
            if (const auto found = gaps_.constFind(place); found != gaps_.cend()) {
                gap = *found;
                before = link.role & Doubted;
            } else
                doubted |= link.role & Doubted;
            steps[i] = {link.role & Missed || int(i) == gap, bool(link.role & Earlier), doubted,
                        losses && rows[i].feeOnly, rests_.value(place)};
            if ((link.role & (Turned | Chained)) == Turned)
                doubted = false;
            if (int(i) == gap)
                doubted |= std::exchange(before, false);
            at = link.from;
        }
        return steps;
    }

  private:
    struct Link {
        quint8 from = 0, role = 0;
    };
    int towards(int side) const { return side * direction_; }
    static Told result(const Row& r, bool losses) { return losses && r.feeOnly ? Told::Nothing : r.told; }
    static double amountOf(const Row& r, bool losses) { return losses && r.feeOnly ? 0 : r.amount; }
    bool mayOpen(const Row& r, bool losses) const {
        return leg_ ? r.side == leg_ : !r.reliable || result(r, losses) != Told::Amount;
    }

    void step(const std::vector<Row>& rows, size_t at) {
        const auto& r = rows[at];
        next_.clear();
        for (size_t i = 0; i < worlds_.size(); ++i) {
            auto w = worlds_[i];
            w.from = quint8(i);
            w.role = 0;
            w.rest = 0;
            w.gap = -1;
            if (undecided_ && r.feeOnly && !w.losses)
                w.cost += Coincidence;
            if (!follow(w, r)) {
                miss(w, r);
                reopen(w, rows, at);
            }
        }
        const auto cheaper = [](const World& a, const World& b) { return a.cost < b.cost; };
        std::stable_sort(next_.begin(), next_.end(), cheaper);
        while (next_.back().cost > next_.front().cost + 3 * Missing)
            next_.pop_back();
        if (next_.size() > Kept) { // The best of each kind stays, however many others are as good.
            std::array<bool, 12> seen{};
            std::stable_partition(next_.begin(), next_.end(), [&seen](const World& w) {
                return !std::exchange(seen[size_t((w.side + 1) * 4 + w.older * 2 + w.losses)], true);
            });
            next_.resize(Kept);
            std::stable_sort(next_.begin(), next_.end(), cheaper);
        }
        for (size_t i = 0; i < Kept; ++i)
            links_.push_back(i < next_.size() ? Link{next_[i].from, next_[i].role} : Link{});
        for (size_t i = 0; i < next_.size(); ++i) {
            if (next_[i].rest > 0)
                rests_.insert(at * Kept + i, next_[i].rest);
            if (next_[i].gap >= 0)
                gaps_.insert(at * Kept + i, next_[i].gap);
        }
        std::swap(worlds_, next_);
    }
    // Two ways to the same position differ in nothing that follows.
    void take(const World& w) {
        for (auto& other : next_) {
            if (other.side != w.side || other.older != w.older || other.losses != w.losses || other.sizes != w.sizes ||
                exceeds(other.open, w.open) || exceeds(w.open, other.open) || !matches(other.worth, w.worth) ||
                other.doubts != w.doubts || (stated_ && !matches(other.run, w.run)))
                continue;
            bool same = !w.older || matches(other.olderMost, w.olderMost);
            for (int i = 0; w.older && i < SizeCount; ++i) // Statements only use the first.
                same &= (!(w.sizes >> i & 1) && !(stated_ && i == 0)) ||
                        (matches(other.least[i], w.least[i]) && matches(other.most[i], w.most[i]));
            if (!same)
                continue;
            if (w.cost < other.cost)
                other = w;
            return;
        }
        next_.push_back(w);
    }
    bool follow(World w, const Row& r) {
        if (w.side && w.side != r.side)
            return w.older ? closeOlder(w, r, false) : closeKnown(w, r);
        if (!mayOpen(r, w.losses))
            return false;
        if (w.older) { // The average moves towards the price, at most as far as one older unit lets it.
            const double share = r.quantity / (r.quantity + w.open + 1);
            for (int i = 0; i < SizeCount; ++i) {
                if (r.value > w.most[i])
                    w.most[i] += (r.value - w.most[i]) * share;
                if (r.value < w.least[i])
                    w.least[i] += (r.value - w.least[i]) * share;
            }
        }
        w.enter(r, r.quantity);
        const int doubt = !leg_ && !r.reliable && r.told == Told::Amount ? Unlikely : 0;
        w.cost += doubt;
        w.doubts += doubt;
        ++w.added;
        take(w);
        return true;
    }
    bool closeKnown(World w, const Row& r, bool resized = false) {
        const bool surplus = exceeds(r.quantity, w.open);
        if (surplus && leg_)
            return false;
        const double part = std::min(r.quantity, w.open);
        bool proof = false;
        if (r.reliable && !(r.stated ? agrees(w, r, part, &proof) : fits(w, r, part, &proof)))
            return false;
        if (resized && !proof)
            return false;
        if (surplus && !proof)
            w.role |= w.unproved ? Turned | Chained : Turned;
        w.unproved = !proof && (w.unproved || surplus);
        const int doubts = w.doubts;
        w.leave(r, part);
        w.added = 0;
        if (w.open == 0) {
            w.side = 0;
            if (surplus) {
                w.enter(r, r.quantity - part);
                w.doubts = doubts;
            } else // Quantities that match to the end outweigh such an amount.
                w.cost -= doubts;
        }
        take(w);
        return true;
    }
    // Closes an older position of unknown quantity, together with the known one.
    // If the known fills alone explain the amount in a contract of some size, the
    // contract hardly has another one.
    bool closeOlder(const World& w, const Row& r, bool forced) {
        const auto own = r.reliable && !r.stated && !forced ? ownSizes(w, r) : quint16(0);
        if (!own)
            return closeBoth(w, r, forced);
        auto same = w, other = w;
        same.sizes &= own;
        other.sizes &= quint16(~own);
        other.cost += same.sizes ? OtherSize : OnceMore;
        const bool explained = same.sizes && closeBoth(same, r, false);
        return (other.sizes && closeBoth(other, r, false)) || explained;
    }
    // The fill may also turn it.
    bool closeBoth(const World& w, const Row& r, bool forced) {
        auto part = w, turned = w;
        // At least one more than the known ones was open.
        const bool beyond = exceeds(r.quantity, w.open), rest = !leg_ && exceeds(r.quantity, w.open + 1);
        const bool enough = !exceeds(r.quantity, w.open + w.olderMost);
        bool closes = enough, turns = rest, own = false;
        found_ = false;
        if (r.reliable && r.stated) {
            const bool may = mayRealize(part, r, &own);
            closes = may && enough;
            turns = may && rest;
            turned = part;
        } else if (r.reliable) {
            closes = enough && pins(part, r, &own);
            turns = rest && mayTurn(turned, r);
        }
        if (forced && !closes && !turns && !found_) {
            closes = true;
            turns = rest;
            part = turned = w;
            part.cost = turned.cost += Coincidence;
        }
        part.added = turned.added = 0;
        if (closes) {
            part.role |= own ? 0 : Earlier;
            if (part.open > 0)
                part.leave(r, std::min(r.quantity, part.open));
            if (beyond || (forced && part.open == 0)) { // Perhaps that was all of it.
                auto flat = part;
                flat.cost += beyond ? 0 : Larger;
                flat.older = flat.larger = false;
                flat.side = 0;
                take(flat);
            }
            if (beyond) {
                part.cost += part.larger ? 0 : Larger;
                part.larger = true;
                part.olderMost -= r.quantity - w.open;
            }
            if (exceeds(part.olderMost, 0))
                take(part);
        }
        if (turns) { // An unknown rest of this fill is open.
            turned.cost += Surplus;
            turned.larger = false;
            turned.olderMost = r.quantity - w.open - 1;
            turned.role |= Earlier;
            turned.side = r.side;
            turned.clear();
            turned.least.fill(r.value);
            turned.most.fill(r.value);
            take(turned);
        }
        return closes || turns || std::exchange(found_, false);
    }
    // Nothing explains the fill but others that are missing before it.
    void miss(World w, const Row& r) {
        const auto was = w;
        w.cost += Missing + (w.unproved ? Unproved : 0);
        const auto ended = quint8((w.open > 0 ? Missed : 0) | (w.unproved ? Doubted : 0));
        w.older = w.larger = w.unproved = false;
        const auto none = [&](int side) {
            auto n = w;
            n.role = ended;
            n.side = side;
            n.added = 0;
            n.clear();
            return n;
        };
        if (mayOpen(r, w.losses)) { // Nothing was open any more.
            auto opened = none(0);
            opened.enter(r, r.quantity);
            opened.added = 1;
            take(opened);
        }
        const auto unknown = [&](World older) {
            older.role |= was.unproved ? Doubted : 0;
            older.older = true;
            older.olderMost = Unlimited;
            older.least.fill(0);
            older.most.fill(Unlimited);
            closeOlder(older, r, true);
        };
        if (was.side && was.side != r.side) { // Something was added to the position.
            unknown(w);
            if (!r.stated) {
                auto other = was;
                other.cost += Resized;
                other.sizes = candidates_;
                closeKnown(std::move(other), r, true);
            }
        } else if (leg_ ? r.side != leg_ : result(r, w.losses) == Told::Amount) // The other side was open.
            unknown(none(-r.side));
    }

    // The fills that are missing had ended the position. Only the last ones that
    // are known opened what this one closes.
    void reopen(const World& was, const std::vector<Row>& rows, size_t at) {
        const auto& r = rows[at];
        if (r.stated || was.side == r.side)
            return;
        auto w = was;
        w.cost += Missing + (w.unproved ? Unproved : 0);
        w.role = w.unproved ? Doubted : 0;
        w.older = w.larger = w.unproved = false;
        w.side = 0;
        w.clear();
        for (size_t i = 1; i <= was.added && exceeds(was.open, w.open + rows[at - i].quantity); ++i) {
            w.enter(rows[at - i], rows[at - i].quantity);
            w.gap = int(at - i);
            closeKnown(w, r);
        }
    }

    // Whether an exchange, which calculates with exact averages, would show this
    // amount. Keeps the contract sizes that explain it.
    bool fits(World& w, const Row& r, double part, bool* proof) const {
        const double gain = towards(w.side) * part * (r.value - w.average());
        quint16 kept = 0;
        for (int i = 0; i < SizeCount; ++i) {
            const double expected = gain * sizes_[i];
            const double room = part * r.value * sizes_[i] * Rounding + SmallestUnit;
            if (!(w.sizes >> i & 1) || std::abs(r.amount - expected) > room)
                continue;
            kept |= quint16(1 << i);
            *proof |= std::abs(expected) > 4 * room;
        }
        return keep(w, kept);
    }
    // An amount can be larger than any contract of that price would realize.
    bool keep(World& w, quint16 kept) const {
        w.cost += (w.sizes & likely_) && !(kept & likely_) ? Disagrees : 0;
        w.sizes = kept;
        return kept;
    }
    // The amount tells the average of an older position, for each size.
    bool pins(World& w, const Row& r, bool* own) const {
        quint16 kept = 0;
        bool known = false, same = w.open > 0;
        for (int i = 0; i < SizeCount; ++i) {
            const double room = roomOf(r, i), average = averageOf(w, r, i);
            if (!(w.sizes >> i & 1) || average <= 0 || average < w.least[i] - room || average > w.most[i] + room)
                continue;
            // Rounding hides any amount in a contract that is large enough.
            if (!(likely_ >> i & 1) && r.amount != 0 && std::abs(average - r.value) <= 4 * room)
                continue;
            kept |= quint16(1 << i);
            known |= w.most[i] - w.least[i] <= 8 * room;
            same &= w.open > 0 && std::abs(average - w.average()) <= 2 * room;
            w.least[i] = std::max(w.least[i], average - room);
            w.most[i] = std::min(w.most[i], average + room);
        }
        *own = same && kept && !exceeds(r.quantity, w.open);
        w.cost += !known ? guess(same, r) : *own && r.amount != 0 ? Repeated : 0;
        return keep(w, kept);
    }
    double roomOf(const Row& r, int size) const {
        return r.value * Rounding + SmallestUnit / (r.quantity * sizes_[size]);
    }
    double averageOf(const World& w, const Row& r, int size) const {
        return r.value - towards(w.side) * r.amount / (r.quantity * sizes_[size]);
    }
    // The sizes for which the known fills alone explain what this one realized.
    quint16 ownSizes(const World& w, const Row& r) const {
        quint16 own = 0;
        for (int i = 0; w.open > 0 && !exceeds(r.quantity, w.open) && i < SizeCount; ++i)
            if (const double room = roomOf(r, i); candidates_ >> i & 1 && std::abs(r.value - w.average()) > 4 * room &&
                                                  std::abs(averageOf(w, r, i) - w.average()) <= 2 * room)
                own |= quint16(1 << i);
        return own;
    }
    static int guess(bool same, const Row& r) { return same ? SamePrice : r.amount == 0 ? Coincidence : Average; }
    // A fill that closes less than its quantity opens the rest on the other side.
    // A known average even tells how much.
    bool mayTurn(World& w, const Row& r) {
        quint16 kept = 0;
        bool known = false, same = w.open > 0;
        const double least = w.open + 1, most = std::min(r.quantity - 1, w.open + w.olderMost);
        for (int i = 0; i < SizeCount; ++i) {
            if (!(w.sizes >> i & 1))
                continue;
            const double unit = towards(w.side) * r.amount / sizes_[i]; // Of one contract, times the quantity closed.
            const double room = r.value * Rounding + SmallestUnit / (least * sizes_[i]);
            const double all = r.value - unit / most, one = r.value - unit / least;
            if (std::max(all, one) < w.least[i] - room || std::min(all, one) > w.most[i] + room)
                continue;
            const bool pinned = w.most[i] - w.least[i] <= 8 * room;
            const double gain = r.value - (w.least[i] + w.most[i]) / 2;
            if (pinned && std::abs(gain) > 50 * room) {
                const double closed = unit / gain, whole = std::round(closed);
                const double doubt = closed * 4 * room / std::abs(gain);
                if (doubt < 0.3) {
                    if (std::abs(closed - whole) <= 0.01 + doubt && whole >= least && whole <= most) {
                        auto exact = w;
                        exact.sizes = quint16(1 << i);
                        exact.older = exact.larger = exact.unproved = false;
                        exact.role |= Earlier;
                        exact.rest = r.quantity - whole;
                        exact.clear();
                        exact.enter(r, exact.rest);
                        take(exact);
                        found_ = true;
                    }
                    continue;
                }
            }
            kept |= quint16(1 << i);
            known |= pinned;
            same &= w.open > 0 && std::abs(r.value - w.average()) <= 2 * room;
        }
        w.cost += known ? (same && r.amount != 0 ? Repeated : 0) : guess(same, r);
        return keep(w, kept);
    }

    // Whether the known run moved far enough from its entry price to tell a
    // size, and which sizes explain what it realized once this fill closed it.
    bool telling(const World& w, const Row& r, double part) const {
        const double in = w.run.in, out = w.run.out + part * r.value;
        return std::abs(out - in) > 4 * r.room * (in + out);
    }
    // An amount near zero could be that of any small contract.
    bool counts(const World& w, const Row& r) const {
        return std::abs(w.run.amount + amountOf(r, w.losses)) > 2 * amountDigit_ * (w.run.closes + 1);
    }
    bool explains(double size, const World& w, const Row& r, double part) const {
        return explains(size, w, r, part,
                        (w.run.in + w.run.out + part * r.value) * r.room * size + amountDigit_ * (w.run.closes + 1));
    }
    bool explains(double size, const World& w, const Row& r, double part, double room) const {
        const double gain = towards(w.side) * (w.run.out + part * r.value - w.run.in) * size;
        const double amount = w.run.amount + amountOf(r, w.losses);
        const double own = r.fee * part / r.quantity;
        return std::abs(amount - gain) <= room ||
               (r.grossFees && (std::abs(amount + w.run.exitFees + r.fee - gain) <= room ||
                                std::abs(amount + w.run.exitFees + own - gain) <= room ||
                                std::abs(amount + w.run.fees + own - gain) <= room));
    }
    // As long as no close told one. Rounding could explain any amount with a
    // contract that is large enough.
    bool usual(double size) const { return size > least_ * 0.99 && size < most_ * 1.01; }
    // What closing this quantity against the known lots can realize, for a size.
    bool withinLots(const World& w, const Row& r, double quantity, double size) const {
        const double a = towards(w.side) * quantity * (r.value - w.run.low);
        const double b = towards(w.side) * quantity * (r.value - w.run.high);
        const double amount = amountOf(r, w.losses), room = quantity * r.value * r.room;
        return amount >= (std::min(a, b) - room) * size - amountDigit_ &&
               amount <= (std::max(a, b) + room) * size + amountDigit_;
    }
    // Whether a fill that closed more than is known may tell the size on its own.
    // The amount has to be exact, and not that of units which closed together.
    bool tells(double size, const World& w, const Row& r) const {
        const double amount = std::abs(w.run.amount + amountOf(r, w.losses));
        return std::abs(size - unit_) < 0.01 * unit_ ||
               (usual(size) && whole(size) && !together(w, r) && amount >= 100 * amountDigit_ &&
                explains(size, w, r, w.open, amount * 0.002));
    }
    // Several units, or a contract of a tenth, a hundredth and so on.
    bool whole(double size) const {
        const double power = std::log10(size / unit_);
        return power > -0.01 || std::abs(power - std::round(power)) < 0.01;
    }
    // Whether more units than are known would have earned just as much.
    bool together(const World& w, const Row& r) const {
        return withinLots(w, r, r.quantity, unit_) && !explains(unit_, w, r, w.open);
    }
    // A loss where the prices show a gain, or a gain where they show a loss.
    static bool against(double amount, double gain) { return gain > 0 ? amount < 0 : amount > 0; }
    bool reversed(const World& w, const Row& r, double part) const {
        const double gain = towards(w.side) * (w.run.out + part * r.value - w.run.in);
        const double amount = w.run.amount + amountOf(r, w.losses);
        return against(amount, gain) && against(amount + w.run.fees + r.fee, gain);
    }
    bool explained(const World& w, const Row& r, double part) const {
        const auto& contract = contracts_[w.losses];
        const bool alone = exceeds(r.quantity, w.open) && !contract.certain && telling(w, r, part);
        return std::any_of(contract.sizes.begin(), contract.sizes.end(), [&](double size) {
            return (contract.measured || usual(size)) && (!alone || tells(size, w, r)) && explains(size, w, r, part);
        });
    }
    // A statement is taken as it is, unless a row shows nothing, closes more than
    // is known, or may include something opened before the file begins.
    bool agrees(World& w, const Row& r, double part, bool* proof) const {
        const auto& contract = contracts_[w.losses];
        const bool surplus = exceeds(r.quantity, w.open);
        if (result(r, w.losses) == Told::Nothing) {
            const double amount = amountOf(r, w.losses);
            if (contract.sizes.empty() && amount != 0) {
                const double low = towards(w.side) * (r.value - w.run.low);
                const double high = towards(w.side) * (r.value - w.run.high);
                return amount > 0 ? std::max(low, high) > 0 : std::min(low, high) < 0;
            }
            if (contract.sizes.empty() || (!contract.measured && single_))
                return withinLots(w, r, part, unit_);
            return std::any_of(contract.sizes.begin(), contract.sizes.end(), [&](double size) {
                return (contract.measured || usual(size)) && withinLots(w, r, part, size);
            });
        }
        if (exceeds(w.open, part))
            return true;
        if (contract.sizes.empty()) { // Even in another currency a gain is a gain.
            if (!telling(w, r, part) || !reversed(w, r, part))
                return true;
        } else if (explained(w, r, part)) {
            *proof = telling(w, r, part);
            return true;
        }
        w.cost += Disagrees;
        return !surplus;
    }
    // Any lot may have been closed with the older position. But a row without a
    // result closed one that cost its price, and a result of just the known fills
    // means that both were opened at the same price. Then it is theirs alone.
    bool mayRealize(World& w, const Row& r, bool* own) const {
        const double room = 2 * r.value * r.room;
        const bool known = w.most[0] - w.least[0] <= 4 * room;
        const auto pin = [&](double price) {
            if (price < w.least[0] - room || price > w.most[0] + room)
                return false;
            w.least[0] = w.most[0] = price;
            w.cost += known ? 0 : SamePrice;
            return true;
        };
        if (result(r, w.losses) == Told::Nothing) {
            const bool same = w.open > 0 && r.value >= w.run.low - room && r.value <= w.run.high + room;
            return (known || same) && pin(r.value);
        }
        const double part = std::min(r.quantity, w.open);
        if (w.open == 0 || exceeds(w.open, r.quantity) || !telling(w, r, part) || !explained(w, r, part)) {
            w.cost += known ? 0 : Average;
            return !known || withKnown(w, r);
        }
        if (!exceeds(r.quantity, w.open)) {
            w.cost += known ? Repeated : 0;
            *own = true;
            return pin(w.run.in / w.run.quantity);
        }
        w.cost += Coincidence;
        return true;
    }
    // Whether an older lot at its known price and the known lots explain it.
    bool withKnown(const World& w, const Row& r) const {
        const auto& contract = contracts_[w.losses];
        const double older = (w.least[0] + w.most[0]) / 2, amount = amountOf(r, w.losses);
        const double a = towards(w.side) * r.quantity * (r.value - (w.open > 0 ? std::min(older, w.run.low) : older));
        const double b = towards(w.side) * r.quantity * (r.value - (w.open > 0 ? std::max(older, w.run.high) : older));
        const double least = std::min(a, b), most = std::max(a, b), room = 2 * r.quantity * r.value * r.room;
        const double fees = r.grossFees ? w.run.fees + r.fee : 0;
        return contract.sizes.empty() || std::any_of(contract.sizes.begin(), contract.sizes.end(), [&](double size) {
                   return (contract.measured || usual(size)) &&
                          amount + std::max(fees, 0.0) >= (least - room) * size - amountDigit_ &&
                          amount + std::min(fees, 0.0) <= (most + room) * size + amountDigit_;
               });
    }
    // Follows the known fills alone. A turn counts less than a plain close, which
    // may have closed something older as well.
    void vote(const std::vector<Row>& rows, int leg, bool losses, double size, Votes& votes) const {
        World none;
        none.losses = losses;
        auto w = none;
        for (const auto& r : rows) {
            if (!w.side || w.side == r.side) {
                if (!leg && result(r, losses) == Told::Amount)
                    w = none;
                else
                    w.enter(r, r.quantity);
                continue;
            }
            const bool surplus = exceeds(r.quantity, w.open);
            const double part = std::min(r.quantity, w.open);
            if (r.reliable && result(r, losses) == Told::Nothing && !withinLots(w, r, part, size)) {
                w = none; // It rather opened the other side.
                if (!leg)
                    w.enter(r, r.quantity);
                continue;
            }
            if (r.reliable && !exceeds(w.open, r.quantity) && telling(w, r, part)) {
                const int weight = !counts(w, r) ? 0 : surplus ? 2 : 3;
                if (explains(size, w, r, part) && (!surplus || (whole(size) && !together(w, r)))) {
                    votes.explained += weight;
                    votes.closes += weight > 0;
                    votes.plain |= weight == 3;
                } else if (surplus) {
                    votes.refused += weight;
                    w = none;
                    continue;
                } else
                    votes.against += weight;
            }
            w.leave(r, part);
            if (w.open == 0) {
                w.side = 0;
                if (surplus && !leg)
                    w.enter(r, r.quantity - part);
            }
        }
    }

    const double unit_, amountDigit_;
    const int direction_;
    double least_, most_; // Sizes that are usual for the prices and fees.
    bool single_ = true;  // One unit is a contract, unless the fees say otherwise.
    std::array<double, SizeCount> sizes_{};
    quint16 candidates_ = 0, likely_ = 0;
    std::array<Contract, 2> contracts_; // As written, and with fees listed as losses.
    int leg_ = 0;
    bool stated_ = false, undecided_ = false, found_ = false;
    std::vector<World> worlds_, next_;
    std::vector<Link> links_;
    QHash<size_t, double> rests_;
    QHash<size_t, int> gaps_;
};
int digits(const QString& text) {
    return text.contains('.') ? int(text.size() - text.indexOf('.') - 1) : 0;
}
} // namespace

bool spotMarket(const QString& market) {
    return market.compare("spot", Qt::CaseInsensitive) == 0 || market == "현물";
}
bool hedgeLeg(const Event& e) {
    return e.positionSide == "LONG" || e.positionSide == "SHORT";
}
bool inverseContract(const Event& e) {
    static const QRegularExpression dollars(QStringLiteral("\\A[-_/]?USD(?![TC])"));
    return !spotMarket(e.market) && !e.currency.isEmpty() && e.symbol.startsWith(e.currency) &&
           dollars.match(e.symbol.mid(e.currency.size())).hasMatch();
}
QString grossAmount(const Event& e) {
    return e.sourceType == NetOfFee && !e.cost.isEmpty() && !e.amount.isEmpty() ? sumAssetAmounts({e.amount, e.cost})
                                                                                : e.amount;
}

QList<FillRole> explainFills(const QList<Event>& fills, const QSet<QString>& doubtful) {
    QList<FillRole> roles(fills.size());
    if (fills.isEmpty() || spotMarket(fills.first().market))
        return roles;
    int quantityDigits = 0, priceDigits = 0, amountDigits = 0;
    double highest = 0;
    bool stated = false, feeOnly = false, freeOpenings = false;
    for (const auto& e : fills) {
        quantityDigits = std::max(quantityDigits, digits(e.quantity));
        priceDigits = std::max(priceDigits, digits(e.price));
        amountDigits = std::max(amountDigits, digits(e.amount));
        highest = std::max(highest, e.price.toDouble());
    }
    const bool inverse = inverseContract(fills.first());
    const double unit = std::pow(10, -quantityDigits), priceDigit = std::pow(10, -priceDigits);
    std::array<std::vector<Row>, 3> legs;
    std::array<std::vector<qsizetype>, 3> places;
    for (qsizetype i = 0; i < fills.size(); ++i) {
        const auto& e = fills[i];
        const double price = e.price.toDouble();
        Row r;
        r.side = e.side == "BUY" ? 1 : -1;
        r.stated = e.sourceType.isEmpty() || e.sourceType == NetOfFee;
        r.quantity = std::round(e.quantity.toDouble() / unit);
        r.value = inverse ? 1 / price : price;
        r.amount = grossAmount(e).toDouble();
        r.fee = e.costCurrency == e.currency ? e.cost.toDouble() : 0;
        const bool paid = !e.cost.isEmpty() && e.cost != "0";
        r.feeOnly = e.sourceType.isEmpty() && paid && e.amount == negate(e.cost);
        r.grossFees = e.sourceType.isEmpty();
        r.told = e.amount.isEmpty()                                           ? Told::Unknown
                 : e.amount == "0" || (e.sourceType == NetOfFee && !r.amount) ? Told::Nothing
                                                                              : Told::Amount;
        r.reliable = r.told != Told::Unknown && !doubtful.contains(e.id);
        if (r.stated)
            r.room = priceDigit / price;
        stated |= r.stated;
        feeOnly |= r.feeOnly;
        freeOpenings |= e.sourceType.isEmpty() && paid && e.amount == "0";
        const size_t leg = !hedgeLeg(e) ? 0 : e.positionSide == "LONG" ? 1 : 2;
        legs[leg].push_back(r);
        places[leg].push_back(i);
    }
    const bool maybeLosses = feeOnly && !freeOpenings;
    Explainer explainer(unit, std::pow(10, -amountDigits), inverse, highest);
    if (fills.first().provider == "binance" && !inverse)
        explainer.countUnits();
    else if (stated)
        explainer.measure(legs, maybeLosses);
    for (size_t leg = 0; leg < legs.size(); ++leg) {
        const auto found = explainer.explain(legs[leg], LegSides[leg], maybeLosses);
        for (size_t i = 0; i < found.size(); ++i) {
            auto& role = roles[places[leg][i]];
            role.missed = found[i].missed;
            role.earlier = found[i].earlier;
            role.doubted = found[i].doubted;
            role.feeOnly = found[i].feeOnly;
            if (found[i].rest > 0)
                role.rest = decimal::multiply(QString::number(found[i].rest, 'f', 0),
                                              QString::number(unit, 'f', quantityDigits));
        }
    }
    return roles;
}
} // namespace keefi::report
