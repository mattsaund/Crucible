// SPDX-License-Identifier: MIT
//
// The calls a page makes to the program behind it, each let go of once it is
// answered.
//
// The webview library (0.12) keeps what every call waits on in a table that
// nothing is ever taken out of. What a call waits on holds what it was
// answered with, so a page kept every answer it had been given for as long as
// its window was open: each list, each file it showed, each line of a
// terminal, and something for every push of a reply. A few minutes of prompts
// and of going to Settings and back took what the page held from 29,000
// objects to 95,000, all of it gone through again each time it was searched
// for garbage. Let go of, the same use ends at 32,000.
//
// So the two functions that keep that table are replaced, before the page's
// own scripts run, by ones that take a call out of theirs as it is answered.
// They ask and answer as the library's do: the window's side sees no
// difference, and window.rpc and the rest go through them without knowing.
// Crucible's own window has this (src/gui/window.cpp), and so has a page made
// into an app (tools/app_runner.cpp). The script goes in with webview::init,
// which runs it after the library's own.
#pragma once

#include <string_view>

namespace crucible::tools {

inline constexpr std::string_view kPageCalls = R"JS((function () {
  var bridge = window.__webview__;
  var kind = bridge && Object.getPrototypeOf(bridge);
  if (!kind || typeof kind.call !== 'function' || typeof kind.onReply !== 'function') return;

  var waiting = new Map();
  // Every page loaded has a mark of its own, as each call of the library's
  // has: an answer on its way to the page before a reload is nobody's here.
  var bytes = window.crypto.getRandomValues(new Uint8Array(16));
  var mark = Array.prototype.map.call(bytes, function (n) { return ('0' + n.toString(16)).slice(-2); }).join('');
  var made = 0;

  kind.call = function (method) {
    var id = mark + '.' + (made += 1);
    var params = Array.prototype.slice.call(arguments, 1);
    var answer = new Promise(function (resolve, reject) { waiting.set(id, { resolve: resolve, reject: reject }); });
    this.post(JSON.stringify({ id: id, method: method, params: params }));
    return answer;
  };

  kind.onReply = function (id, status, result) {
    var asked = waiting.get(id);
    if (!asked) return;
    waiting.delete(id);
    if (result !== undefined) {
      try {
        result = JSON.parse(result);
      } catch (e) {
        asked.reject(new Error('Failed to parse binding result as JSON'));
        return;
      }
    }
    if (status === 0) asked.resolve(result); else asked.reject(result);
  };

  // How many are not answered yet.
  kind.unanswered = function () { return waiting.size; };
})();)JS";

}  // namespace crucible::tools
