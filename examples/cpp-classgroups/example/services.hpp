// The services.  Ordinary classes: no base class, no macro, no classgroup header,
// and no mention of each other.  Each can be unit-tested alone.
#pragma once
#include <map>
#include <string>
#include <utility>
#include <vector>

struct Card { std::string name; int power; };

class CardService {
public:
    explicit CardService(std::string dir) : dir_(std::move(dir)) {
        cards_ = {{"bolt", 3}, {"bear", 2}, {"wall", 0}};
    }
    int power(const std::string& name) const {
        for (const auto& c : cards_) if (c.name == name) return c.power;
        return 0;
    }
    const std::string& dir() const { return dir_; }
private:
    std::string dir_;
    std::vector<Card> cards_;
};

class EffectProcessor {
public:
    void record(const std::string& what) { log_.push_back(what); }
    const std::vector<std::string>& log() const { return log_; }
private:
    std::vector<std::string> log_;
};

class TriggerManager {
public:
    void arm(int n) { armed_ += n; }
    bool take() { return armed_ > 0 && armed_-- > 0; }
private:
    int armed_ = 0;
};

class MatchService {
public:
    int life(const std::string& player) const {
        const auto it = life_.find(player);
        return it == life_.end() ? 20 : it->second;
    }
    void hurt(const std::string& player, int amount) { life_[player] = life(player) - amount; }
    void push(std::string card) { stack_.push_back(std::move(card)); }
    bool empty() const { return stack_.empty(); }
    std::string pop() { auto c = stack_.back(); stack_.pop_back(); return c; }
private:
    std::map<std::string, int> life_;
    std::vector<std::string> stack_;
};

class CombatPriority {
public:
    bool pass() { return ++passed_ % 2 == 0; }   // both players passed
private:
    int passed_ = 0;
};
