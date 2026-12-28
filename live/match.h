// Tells which thing in the edited source is which one in an earlier version of it.
#pragma once

#include "types.h"

#include <ranges>

// Without the space around them
inline std::vector <std::string_view> split_lines (const std::vector <uint8_t>& source)
{
  std::vector <std::string_view> lines;
  std::string_view               text ((const char*)source.data (), source.size ());

  while (! text.empty ())
  {
    const size_t     eol  = min (text.find ('\n'), text.size ());
    std::string_view line = text.substr (0, eol);
    text.remove_prefix (min (eol + 1, text.size ()));

    while (! line.empty () && isspace ((unsigned char)line.front ())) line.remove_prefix (1);
    while (! line.empty () && isspace ((unsigned char)line.back  ())) line.remove_suffix (1);
    lines.push_back (line);
  }
  return lines;
}

// A place is a line that both versions have, or everything between two such lines
class Places
{
public:
  Places (const std::vector <uint8_t>& before, const std::vector <uint8_t>& after)
  {
    const auto edited = split_lines (after);
    texts.assign (edited.begin (), edited.end ());

    match_lines (split_lines (before), edited);
    for (const auto& [from, to] : lines) unchanged.insert (to);
  }

  uint32_t before (uint32_t line) const
  {
    const auto next = lines.upper_bound (line);
    if (next == lines.begin ()) return 1;
    const auto [from, to] = *std::prev (next);
    return from == line ? to * 2 : to * 2 + 1;
  }

  uint32_t after (uint32_t line) const
  {
    const auto next = unchanged.upper_bound (line);
    if (next == unchanged.begin ()) return 1;
    const uint32_t last = *std::prev (next);
    return last == line ? line * 2 : last * 2 + 1;
  }

  // Of a line in the edited source
  std::string_view text (uint32_t line) const { return line && line <= texts.size () ? texts [line - 1] : std::string_view (); }

private:
  std::vector <std::string>     texts;
  std::map <uint32_t, uint32_t> lines;     // From the earlier version to the edited one
  std::set <uint32_t>           unchanged; // In the edited one

  void match_lines (const std::vector <std::string_view>& a, const std::vector <std::string_view>& b)
  {
    size_t head = 0, tail = 0;
    while (head < min (a.size (), b.size ())        && a [head] == b [head])                                         ++head;
    while (tail < min (a.size (), b.size ()) - head && a [a.size () - 1 - tail] == b [b.size () - 1 - tail]) ++tail;

    for (size_t i = 0; i < head; ++i) lines [(uint32_t)i + 1]           = (uint32_t)i + 1;
    for (size_t i = 0; i < tail; ++i) lines [(uint32_t)(a.size () - i)] = (uint32_t)(b.size () - i);

    // What is left in between, by Myers' algorithm: the fewest lines removed and added. x and y are how many lines of a and b
    // are done, k = x - y, and reached [k] is the furthest x with that many changes.
    const int n = (int)(a.size () - head - tail), m = (int)(b.size () - head - tail), most = min (n + m, 5000);
    if (n == 0 || m == 0) return;

    std::vector <int>               reached (2 * most + 3);
    std::vector <std::vector <int>> earlier; // Before each step, from -changes - 1
    const auto at = [&](int k) -> int& { return reached [k + most + 1]; };

    const auto from_above = [](int k, int changes, int left, int right) { return k == -changes || (k != changes && left < right); };

    for (int changes = 0; changes <= most; ++changes)
    {
      earlier.emplace_back (&at (-changes - 1), &at (changes + 1) + 1);

      for (int k = -changes; k <= changes; k += 2)
      {
        int x = from_above (k, changes, at (k - 1), at (k + 1)) ? at (k + 1) : at (k - 1) + 1;
        while (x < n && x - k < m && a [head + x] == b [head + x - k]) ++x;
        at (k) = x;

        if (x < n || x - k < m) continue;

        // Done, and now back the way it came
        for (int y = x - k; changes >= 0; --changes)
        {
          const auto before = [&](int k) { return earlier [changes] [k + changes + 1]; };
          const int  now    = x - y, last = from_above (now, changes, before (now - 1), before (now + 1)) ? now + 1 : now - 1;

          for (; x > before (last) && y > before (last) - last; --x, --y)
            lines [(uint32_t)(head + x)] = (uint32_t)(head + y);
          x = before (last), y = x - last;
        }
        return;
      }
    }
  }
};

// Something the compiler named by counting
struct Item
{
  std::string            group;     // Its name without the numbers
  std::string            word;      // What the source calls it
  std::vector <uint32_t> lines;     // Where it is used, or defined. The compiler can move a use to a line above it.
  uint32_t               order = 0; // On the last line
  std::string_view       name  = { };   // If it can't have changed: other files can use it, and it is not in the source that was compared
};

struct Match
{
  // For each item in the edited source
  std::vector <int>  before;  // Which of the earlier ones it is, or -1
  std::vector <bool> unclear; // It may be one of several
  std::vector <bool> known;   // There was something like it
  std::vector <bool> moved;   // That is in another place, or gone
};

// The same thing is in the same places in both, whatever the compiler called it
inline Match match_items (const std::vector <Item>& before, const std::vector <Item>& after, const Places& places)
{
  Match                                                                                 match;
  std::map <std::string_view, std::pair <std::vector <int>, std::vector <int>>>         groups;
  std::vector <std::set <uint32_t>>                                                     from (before.size ()), to (after.size ());

  match.before.assign (after.size (), -1);
  for (auto* flags : { &match.unclear, &match.known, &match.moved }) flags->assign (after.size (), false);

  for (size_t i = 0; i < before.size (); ++i)
  {
    groups [before [i].group].first.push_back ((int)i);
    for (const uint32_t line : before [i].lines) from [i].insert (places.before (line));
  }
  for (size_t i = 0; i < after.size (); ++i)
  {
    groups [after [i].group].second.push_back ((int)i);
    for (const uint32_t line : after [i].lines) to [i].insert (places.after (line));
  }

  const auto changed = [](uint32_t place) { return place % 2 != 0; };

  // A line with only a brace says little
  const auto weight = [&](uint32_t place)
  {
    return changed (place) || std::ranges::any_of (places.text (place / 2), [](unsigned char c) { return isalnum (c); }) ? 4 : 1;
  };

  // How much of the places where they are used is the same, up to 1000
  const auto score = [&](int a, int b)
  {
    // If the edit took away one use and added another elsewhere, only a line that names it shows that it is the same
    const bool same_edit = std::ranges::any_of (from [a], [&](uint32_t p) { return changed (p) && to [b].contains (p); }),
               unsure    = ! same_edit && std::ranges::any_of (from [a], changed) && std::ranges::any_of (to [b], changed);

    int same = 0, total = 0;
    for (const uint32_t place : from [a])
    {
      total += weight (place);
      if (! to [b].contains (place)) continue;

      if (! unsure || (! after [b].word.empty () && places.text (place / 2).find (after [b].word) != std::string_view::npos))
        same += weight (place);
    }
    for (const uint32_t place : to [b])
      if (! from [a].contains (place)) total += weight (place);
    return total ? same * 1000 / total : 0;
  };

  const auto sort = [](const std::vector <Item>& items, std::vector <int>& list)
  {
    std::ranges::stable_sort (list, [&](int a, int b)
    {
      const uint32_t x = items [a].lines.empty () ? 0 : items [a].lines.back (), y = items [b].lines.empty () ? 0 : items [b].lines.back ();
      return x != y ? x < y : items [a].order < items [b].order;
    });
  };

  for (auto& [name, group] : groups)
  {
    auto& [olds, news] = group;
    sort (before, olds);
    sort (after,  news);

    for (const int i : news) match.known [i] = ! olds.empty ();

    const auto names = [](const std::vector <Item>& items, const std::vector <int>& list)
    {
      std::map <std::string_view, int> out;
      for (const int i : list) if (! items [i].name.empty ()) out [items [i].name] = i;
      return out;
    };

    const auto old_names = names (before, olds), new_names = names (after, news);
    if (old_names.size () == olds.size () && new_names.size () == news.size () && std::ranges::equal (old_names | std::views::keys, new_names | std::views::keys))
    {
      for (const auto& [text, i] : new_names) match.before [i] = old_names.at (text);
      continue;
    }

    std::map <std::pair <int, int>, int> scores;
    for (const int a : olds)
      for (const int b : news)
        if (const int n = score (a, b)) scores [{ a, b }] = n;

    // The best ones first. Those that are equally good are the same if there are as many of them, in the same order.
    while (! scores.empty ())
    {
      const auto     best = std::ranges::max_element (scores, { }, [](const auto& s) { return s.second; });
      const int      n    = best->second;
      std::set <int> a    = { best->first.first }, b = { best->first.second };

      for (bool grown = true; grown; )
      {
        grown = false;
        for (const auto& [pair, value] : scores)
          if (value == n && a.contains (pair.first) != b.contains (pair.second))
            a.insert (pair.first), b.insert (pair.second), grown = true;
      }

      std::vector <int> x, y;
      std::ranges::copy_if (olds, std::back_inserter (x), [&](int i) { return a.contains (i); });
      std::ranges::copy_if (news, std::back_inserter (y), [&](int i) { return b.contains (i); });

      bool clear = x.size () == y.size ();
      for (size_t i = 0; clear && i < x.size (); ++i)
      {
        const auto it = scores.find ({ x [i], y [i] });
        clear = it != scores.end () && it->second == n;
      }
      for (size_t i = 0; i < y.size (); ++i)
        if (clear) match.before [y [i]] = x [i]; else match.unclear [y [i]] = true;

      std::erase_if (olds,   [&](int i) { return a.contains (i); });
      std::erase_if (news,   [&](int i) { return b.contains (i); });
      std::erase_if (scores, [&](const auto& s) { return a.contains (s.first.first) || b.contains (s.first.second); });
    }
    if (olds.empty () || news.empty ()) continue;

    // Without a line for some of them, the order has to do. Of the others, those on lines that both versions have were only
    // moved by the compiler, and the edit took away or added the rest.
    const auto unknown = [](const auto& list, const auto& where) { return std::ranges::any_of (list, [&](int i) { return where [i].empty (); }); };
    const bool by_order = unknown (olds, from) || unknown (news, to);

    const std::vector <int> rest = news;
    size_t                  gone = olds.size ();

    if (! by_order)
    {
      std::erase_if (olds, [&](int i) { return std::ranges::any_of (from [i], changed); });
      std::erase_if (news, [&](int i) { return std::ranges::any_of (to   [i], changed); });
    }

    // If there is only one left, a use can even have moved to a line that was added
    if (! by_order && olds.size () == 1 && rest.size () == 1) news = rest;

    if (olds.size () == news.size () && (by_order || news.size () == 1))
    {
      for (size_t i = 0; i < news.size (); ++i) match.before [news [i]] = olds [i];
      gone -= olds.size ();
    }
    else if (by_order || olds.size () == news.size ())
      for (const int i : news) match.unclear [i] = true;

    for (const int i : rest)
      if (gone && match.before [i] < 0 && ! match.unclear [i]) match.moved [i] = true;
  }
  return match;
}
