// Codelab page behaviour: copy buttons, the progress rail, the phone progress bar. No dependencies.
(function () {
  "use strict";
  var CHECK = '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M3.2 8.4l3 3 6.6-7" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/></svg>';

  function copyText(text) {
    if (navigator.clipboard && window.isSecureContext) {
      return navigator.clipboard.writeText(text);
    }
    return new Promise(function (resolve, reject) {
      var ta = document.createElement("textarea");
      ta.value = text;
      ta.setAttribute("readonly", "");
      ta.style.position = "fixed";
      ta.style.top = "-1000px";
      document.body.appendChild(ta);
      ta.select();
      try { document.execCommand("copy") ? resolve() : reject(); } catch (e) { reject(e); }
      document.body.removeChild(ta);
    });
  }

  document.querySelectorAll(".copy").forEach(function (btn) {
    var label = btn.innerHTML;
    btn.addEventListener("click", function () {
      var card = btn.closest(".card");
      var text = card ? card.getAttribute("data-copy") : "";
      copyText(text || "").then(function () {
        btn.classList.add("ok");
        btn.innerHTML = CHECK + "Copied";
        setTimeout(function () { btn.classList.remove("ok"); btn.innerHTML = label; }, 1600);
      }, function () {
        btn.textContent = "Select and copy";
      });
    });
  });

  var sections = Array.prototype.slice.call(document.querySelectorAll("main section[id]"));
  var links = {};
  document.querySelectorAll(".rail a[href^='#']").forEach(function (a) { links[a.getAttribute("href").slice(1)] = a; });
  var topline = document.querySelector(".topline");
  var topbar = document.querySelector(".topbar");
  var ts = topbar && topbar.querySelector(".ts");
  var tc = topbar && topbar.querySelector(".tc");
  var fill = document.querySelector(".rail .steps .fill");
  var pct = document.querySelector(".rail .pct b");
  var steps = sections.filter(function (s) { return s.classList.contains("step"); });
  var mainEl = document.querySelector("main");

  function update() {
    var y = window.scrollY || window.pageYOffset;
    var vh = window.innerHeight;
    var docH = document.documentElement.scrollHeight - vh;
    var frac = docH > 0 ? Math.min(1, Math.max(0, y / docH)) : 0;
    if (topline) topline.style.width = (frac * 100).toFixed(2) + "%";
    if (topbar) topbar.classList.toggle("on", mainEl && y > mainEl.offsetTop - 80);

    var mark = y + vh * 0.32;
    var cur = null;
    sections.forEach(function (s) { if (s.offsetTop <= mark) cur = s; });
    sections.forEach(function (s) {
      var a = links[s.id];
      if (!a) return;
      a.classList.toggle("cur", s === cur);
      a.classList.toggle("done", cur && s.offsetTop < cur.offsetTop);
    });
    var stepIdx = cur ? steps.indexOf(cur) : -1;
    var doneSteps = 0;
    steps.forEach(function (s, i) { if (cur && s.offsetTop < cur.offsetTop) doneSteps = i + 1; });
    if (cur && steps.length && cur.offsetTop > steps[steps.length - 1].offsetTop) doneSteps = steps.length;
    if (fill) {
      var first = links[steps.length ? steps[0].id : ""];
      var target = stepIdx >= 0 ? links[steps[stepIdx].id] : (doneSteps ? links[steps[doneSteps - 1].id] : null);
      if (first && target) {
        var top = first.offsetTop + first.offsetHeight / 2;
        fill.style.top = top + "px";
        fill.style.height = Math.max(0, target.offsetTop + target.offsetHeight / 2 - top) + "px";
      } else {
        fill.style.height = "0px";
      }
    }
    if (pct) pct.textContent = doneSteps + " of " + steps.length;
    if (ts && cur) ts.textContent = cur.getAttribute("data-title") || "";
    if (tc) tc.textContent = stepIdx >= 0 ? (stepIdx + 1) + " / " + steps.length : (doneSteps === steps.length && steps.length ? "done" : "");
  }
  var ticking = false;
  window.addEventListener("scroll", function () {
    if (!ticking) { ticking = true; requestAnimationFrame(function () { ticking = false; update(); }); }
  }, { passive: true });
  window.addEventListener("resize", update);
  window.addEventListener("load", update);
  update();
})();
