(function (global) {
  function isBlockTag(tag) {
    switch (tag) {
      case "address":
      case "article":
      case "aside":
      case "blockquote":
      case "center":
      case "details":
      case "div":
      case "dl":
      case "dt":
      case "dd":
      case "fieldset":
      case "figcaption":
      case "figure":
      case "footer":
      case "form":
      case "h1":
      case "h2":
      case "h3":
      case "h4":
      case "h5":
      case "h6":
      case "header":
      case "hr":
      case "li":
      case "main":
      case "nav":
      case "ol":
      case "p":
      case "pre":
      case "section":
      case "summary":
      case "table":
      case "tbody":
      case "td":
      case "tfoot":
      case "th":
      case "thead":
      case "tr":
      case "ul":
        return true;
      default:
        return false;
    }
  }

  // 超过该层数的包裹标签会被拍平（丢弃标签本身，保留内部内容）。
  // 只在完整解析发生栈溢出时作为降级方案使用。
  var MAX_TAG_DEPTH = 128;

  function isStackOverflowError(error) {
    var text = String(error && error.message ? error.message : error).toLowerCase();
    return text.indexOf("maximum call stack size exceeded") !== -1 ||
           text.indexOf("stack overflow") !== -1;
  }

  function parseDocument(html, url, depthLimit) {
    var normalized = normalizeHtml(html, depthLimit);
    var parser = new JSDOMParser();
    return parser.parse(normalized, url);
  }

  // 先按完整 HTML 解析；如果 JS 栈溢出，再用 MAX_TAG_DEPTH 拍平深层标签重试。
  function withDepthFallback(html, url, action) {
    try {
      return action(parseDocument(html, url, 0));
    } catch (error) {
      if (!isStackOverflowError(error)) {
        throw error;
      }
      return action(parseDocument(html, url, MAX_TAG_DEPTH));
    }
  }

  // JSDOMParser 要求属性必须是 name="value" 形式；
  // HTML 里的布尔属性（hidden/checked/disabled...）和未加引号的值需要先规范化。
  function normalizeStartTag(tagText) {
    var len = tagText.length;
    var pos = 1;
    while (pos < len && /\s/.test(tagText.charAt(pos))) {
      pos++;
    }
    var nameStart = pos;
    while (pos < len) {
      var c = tagText.charAt(pos);
      if (/\s/.test(c) || c === ">" || c === "/") {
        break;
      }
      pos++;
    }
    if (pos === nameStart) {
      return tagText;
    }

    var out = [tagText.slice(0, pos)];
    var selfClose = false;

    while (pos < len) {
      while (pos < len && /\s/.test(tagText.charAt(pos))) {
        pos++;
      }
      if (pos >= len) {
        break;
      }
      var ch = tagText.charAt(pos);
      if (ch === ">") {
        break;
      }
      if (ch === "/") {
        var look = pos + 1;
        while (look < len && /\s/.test(tagText.charAt(look))) {
          look++;
        }
        if (look < len && tagText.charAt(look) === ">") {
          selfClose = true;
          pos = len;
          break;
        }
        pos++;
        continue;
      }

      var attrStart = pos;
      while (pos < len) {
        var c2 = tagText.charAt(pos);
        if (/\s/.test(c2) || c2 === "=" || c2 === ">" || c2 === "/") {
          break;
        }
        pos++;
      }
      if (pos === attrStart) {
        pos++;
        continue;
      }
      var attrName = tagText.slice(attrStart, pos);
      while (pos < len && /\s/.test(tagText.charAt(pos))) {
        pos++;
      }

      var attrValue = null;
      if (pos < len && tagText.charAt(pos) === "=") {
        pos++;
        while (pos < len && /\s/.test(tagText.charAt(pos))) {
          pos++;
        }
        if (pos < len &&
            (tagText.charAt(pos) === "\"" || tagText.charAt(pos) === "'")) {
          var quote = tagText.charAt(pos);
          var valStart = pos;
          pos++;
          while (pos < len && tagText.charAt(pos) !== quote) {
            pos++;
          }
          if (pos < len) {
            pos++;
          }
          attrValue = tagText.slice(valStart, pos);
        } else {
          var rawStart = pos;
          while (pos < len) {
            var c3 = tagText.charAt(pos);
            if (/\s/.test(c3) || c3 === ">") {
              break;
            }
            if (c3 === "/") {
              var look2 = pos + 1;
              while (look2 < len && /\s/.test(tagText.charAt(look2))) {
                look2++;
              }
              if (look2 < len && tagText.charAt(look2) === ">") {
                break;
              }
            }
            pos++;
          }
          var rawValue = tagText.slice(rawStart, pos);
          attrValue = "\"" + rawValue.replace(/"/g, "&quot;") + "\"";
        }
      } else {
        // HTML 布尔属性，例如 hidden / checked / disabled
        attrValue = "\"\"";
      }

      out.push(" ");
      out.push(attrName);
      out.push("=");
      out.push(attrValue);
    }

    out.push(selfClose ? "/>" : ">");
    return out.join("");
  }

  // maxDepth = 0 表示不限制层数；> 0 时超过层数的开始/结束标签会被丢弃，
  // 内容保留，从而限制 JSDOMParser 的递归深度。
  function normalizeHtml(html, maxDepth) {
    var voidTags = {
      area: true, base: true, br: true, col: true, command: true,
      embed: true, hr: true, img: true, input: true, link: true,
      meta: true, param: true, source: true, track: true, wbr: true
    };

    function isVoidTag(tag) {
      return Object.prototype.hasOwnProperty.call(voidTags, tag);
    }

    function findCloseTag(tag, from) {
      var pos = from;
      while (pos < html.length) {
        var lt = html.indexOf("</", pos);
        if (lt === -1) {
          return -1;
        }
        var after = lt + 2;
        var name = html.substr(after, tag.length);
        if (name.toLowerCase() === tag) {
          var next = html.charAt(after + tag.length);
          if (next === ">" || next === "/" || next === " " || next === "\t" ||
              next === "\n" || next === "\r") {
            return lt;
          }
        }
        pos = lt + 2;
      }
      return -1;
    }

    var out = [];
    var stack = [];
    var emittedDepth = 0;

    function handleCloseTag(tagName, rawText) {
      var match = -1;
      for (var idx = stack.length - 1; idx >= 0; idx--) {
        if (stack[idx].name === tagName) {
          match = idx;
          break;
        }
      }
      if (match === -1) {
        return;
      }
      for (var idx = stack.length - 1; idx > match; idx--) {
        if (stack[idx].emitted) {
          out.push("</" + stack[idx].name + ">");
          emittedDepth--;
        }
      }
      var target = stack[match];
      stack.length = match;
      if (target.emitted) {
        out.push(rawText);
        emittedDepth--;
      }
    }

    var i = 0;
    var len = html.length;
    while (i < len) {
      var lt = html.indexOf("<", i);
      if (lt === -1) {
        out.push(html.slice(i));
        break;
      }
      out.push(html.slice(i, lt));

      if (html.substr(lt, 4) === "<!--") {
        var commentEnd = html.indexOf("-->", lt + 4);
        if (commentEnd === -1) {
          out.push(html.slice(lt));
          break;
        }
        out.push(html.slice(lt, commentEnd + 3));
        i = commentEnd + 3;
        continue;
      }
      if (html.substr(lt, 9).toLowerCase() === "<![cdata[") {
        var cdataEnd = html.indexOf("]]>", lt + 9);
        if (cdataEnd === -1) {
          out.push(html.slice(lt));
          break;
        }
        out.push(html.slice(lt, cdataEnd + 3));
        i = cdataEnd + 3;
        continue;
      }
      var nextChar = html.charAt(lt + 1);
      if (nextChar === "!" || nextChar === "?") {
        var declEnd = html.indexOf(">", lt + 2);
        if (declEnd === -1) {
          out.push(html.slice(lt));
          break;
        }
        out.push(html.slice(lt, declEnd + 1));
        i = declEnd + 1;
        continue;
      }
      if (nextChar === "/") {
        var closeEnd = html.indexOf(">", lt + 2);
        if (closeEnd === -1) {
          out.push(html.slice(lt));
          break;
        }
        var closeRaw = html.slice(lt, closeEnd + 1);
        var closeMatch = /^<\/\s*([a-zA-Z0-9:-]+)/.exec(closeRaw);
        if (closeMatch) {
          handleCloseTag(closeMatch[1].toLowerCase(), closeRaw);
        }
        i = closeEnd + 1;
        continue;
      }

      var j = lt + 1;
      while (j < len) {
        var ch = html.charAt(j);
        if (ch === "\"" || ch === "'") {
          var quote = ch;
          j++;
          while (j < len && html.charAt(j) !== quote) {
            j++;
          }
          if (j < len) {
            j++;
          }
        } else if (ch === ">") {
          break;
        } else {
          j++;
        }
      }
      if (j >= len) {
        out.push(html.slice(lt));
        break;
      }

      var tagText = html.slice(lt, j + 1);
      var nameMatch = /^<\s*([a-zA-Z0-9:-]+)/.exec(tagText);
      var tagName = nameMatch ? nameMatch[1].toLowerCase() : "";
      var k = j - 1;
      while (k > lt && /\s/.test(html.charAt(k))) {
        k--;
      }
      var selfClosing = html.charAt(k) === "/";
      if (isVoidTag(tagName) && !selfClosing) {
        tagText = tagText.replace(/\s*>$/, "/>");
        selfClosing = true;
      }
      tagText = normalizeStartTag(tagText);

      i = j + 1;

      if (!tagName) {
        out.push(tagText);
        continue;
      }

      if (selfClosing) {
        out.push(tagText);
        continue;
      }

      if (tagName === "script" || tagName === "style" ||
          tagName === "textarea" || tagName === "title") {
        out.push(tagText);
        var rawEnd = findCloseTag(tagName, i);
        if (rawEnd === -1) {
          out.push(html.slice(i).replace(/</g, "&lt;"));
          i = len;
          continue;
        }
        out.push(html.slice(i, rawEnd).replace(/</g, "&lt;"));
        var rawCloseEnd = html.indexOf(">", rawEnd);
        if (rawCloseEnd === -1) {
          out.push(html.slice(rawEnd));
          i = len;
          continue;
        }
        out.push(html.slice(rawEnd, rawCloseEnd + 1));
        i = rawCloseEnd + 1;
        continue;
      }

      var emitted = (maxDepth <= 0 || emittedDepth < maxDepth);
      if (emitted) {
        out.push(tagText);
        emittedDepth++;
      }
      stack.push({ name: tagName, emitted: emitted });
    }

    // 自动闭合剩余未闭合的标签。
    for (var s = stack.length - 1; s >= 0; s--) {
      if (stack[s].emitted) {
        out.push("</" + stack[s].name + ">");
      }
    }
    return out.join("");
  }

  function normalizeText(text) {
    return text
      .replace(/\r\n?/g, "\n")
      .replace(/[ \t\f\v]+/g, " ")
      .replace(/ *\n */g, "\n")
      .replace(/\n{3,}/g, "\n\n")
      .replace(/^\s+|\s+$/g, "");
  }

  function collectBlocks(root) {
    var blocks = [];
    var inlineParts = [];

    function flushInline() {
      if (!inlineParts.length) {
        return;
      }
      var text = normalizeText(inlineParts.join(""));
      inlineParts = [];
      if (text) {
        blocks.push({ type: "paragraph", text: text });
      }
    }

    function collectText(node, out) {
      if (!node) {
        return;
      }
      if (node.nodeType === 3) {
        var text = (node.textContent || "").replace(/\s+/g, " ");
        if (text) {
          out.push(text);
        }
        return;
      }
      if (!node.localName) {
        return;
      }
      var tag = node.localName;
      if (tag === "script" || tag === "style" || tag === "noscript" ||
          tag === "template" || tag === "svg") {
        return;
      }
      if (tag === "br") {
        out.push("\n");
        return;
      }
      if (tag === "img") {
        return;
      }
      var block = isBlockTag(tag);
      if (block) {
        out.push("\n");
      }
      var children = node.childNodes || [];
      for (var i = 0; i < children.length; i++) {
        collectText(children[i], out);
      }
      if (block) {
        out.push("\n");
      }
    }

    function textOf(node) {
      var parts = [];
      collectText(node, parts);
      return normalizeText(parts.join(""));
    }

    function addImage(node) {
      var src = node.getAttribute("src") || "";
      var alt = node.getAttribute("alt") || "";
      if (!src && !alt) {
        return;
      }
      flushInline();
      blocks.push({ type: "image", src: src, alt: alt });
    }

    function walkListItems(children, level, ordered) {
      for (var i = 0; i < children.length; i++) {
        var child = children[i];
        var tag = child.localName;
        if (tag === "li") {
          var parts = [];
          var nested = [];
          var nestedItems = [];
          var liChildren = child.childNodes || [];
          for (var j = 0; j < liChildren.length; j++) {
            var liChild = liChildren[j];
            if (liChild.localName === "ul" || liChild.localName === "ol" ||
                liChild.localName === "img") {
              nested.push(liChild);
            } else if (liChild.localName === "li") {
              nestedItems.push(liChild);
            } else {
              collectText(liChild, parts);
            }
          }
          var text = normalizeText(parts.join(""));
          if (text) {
            blocks.push({
              type: "listItem",
              level: level,
              ordered: ordered,
              text: text
            });
          }
          for (var k = 0; k < nested.length; k++) {
            var nestedNode = nested[k];
            if (nestedNode.localName === "ul" || nestedNode.localName === "ol") {
              walkListItems(nestedNode.children || [], level + 1,
                            nestedNode.localName === "ol");
            } else if (nestedNode.localName === "img") {
              addImage(nestedNode);
            }
          }
          for (var n = 0; n < nestedItems.length; n++) {
            walkListItems([nestedItems[n]], level, ordered);
          }
        } else if (tag === "ul" || tag === "ol") {
          walkListItems(child.children || [], level + 1,
                        child.localName === "ol");
        } else if (tag === "img") {
          addImage(child);
        } else if (isBlockTag(tag)) {
          walk(child);
        }
      }
    }

    function walkList(listEl, level) {
      walkListItems(listEl.children || [], level, listEl.localName === "ol");
    }

    function walk(node) {
      if (!node) {
        return;
      }
      if (node.nodeType === 3) {
        var text = (node.textContent || "").replace(/\s+/g, " ");
        if (text) {
          inlineParts.push(text);
        }
        return;
      }
      if (!node.localName) {
        return;
      }
      var tag = node.localName;
      if (tag === "script" || tag === "style" || tag === "noscript" ||
          tag === "template" || tag === "svg") {
        return;
      }
      if (tag === "br") {
        inlineParts.push("\n");
        return;
      }
      if (tag === "img") {
        addImage(node);
        return;
      }
      if (tag === "hr") {
        flushInline();
        blocks.push({ type: "separator" });
        return;
      }
      if (tag === "h1" || tag === "h2" || tag === "h3" ||
          tag === "h4" || tag === "h5" || tag === "h6") {
        flushInline();
        var headingText = textOf(node);
        if (headingText) {
          blocks.push({
            type: "heading",
            level: parseInt(tag.charAt(1), 10),
            text: headingText
          });
        }
        return;
      }
      if (tag === "ul" || tag === "ol") {
        flushInline();
        walkList(node, 0);
        return;
      }
      if (tag === "blockquote") {
        flushInline();
        var quoteText = textOf(node);
        if (quoteText) {
          blocks.push({ type: "quote", text: quoteText });
        }
        return;
      }
      if (tag === "pre") {
        flushInline();
        var code = (node.textContent || "").replace(/\r\n?/g, "\n");
        code = code.replace(/^\n+|\n+$/g, "");
        if (code) {
          blocks.push({ type: "code", text: code });
        }
        return;
      }
      if (isBlockTag(tag)) {
        flushInline();
        var children = node.childNodes || [];
        for (var i = 0; i < children.length; i++) {
          walk(children[i]);
        }
        flushInline();
        return;
      }
      var inlineChildren = node.childNodes || [];
      for (var j = 0; j < inlineChildren.length; j++) {
        walk(inlineChildren[j]);
      }
    }

    walk(root);
    flushInline();
    return blocks;
  }


  function extractFromDocument(doc, options) {
    options.serializer = function (el) { return el; };

    var article = new Readability(doc, options).parse();
    if (!article) {
      throw new Error("__WTREAD_NOT_READERABLE__: Readability.parse() returned null");
    }

    var contentEl = article.content;
    var contentHtml = "";
    var blocks = [];
    if (contentEl && typeof contentEl === "object" && contentEl.localName) {
      contentHtml = contentEl.innerHTML || "";
      blocks = collectBlocks(contentEl);
    } else if (typeof contentEl === "string") {
      contentHtml = contentEl;
    }

    return JSON.stringify({
      title: article.title,
      byline: article.byline,
      dir: article.dir,
      lang: article.lang,
      content: contentHtml,
      textContent: article.textContent,
      length: article.length,
      excerpt: article.excerpt,
      siteName: article.siteName,
      publishedTime: article.publishedTime,
      blocks: blocks
    });
  }

  function __wtread_extract(html, url, optionsJson) {
    var options = JSON.parse(optionsJson || "{}");
    return withDepthFallback(html, url, function (doc) {
      return extractFromDocument(doc, options);
    });
  }

  function isProbablyReaderableDocument(doc, options) {
    var minContentLength = options.minContentLength || 140;
    var minScore = options.minScore || 20;

    var root = doc.body || doc.documentElement;
    if (!root) {
      return false;
    }

    var unlikelyCandidates =
      /-ad-|ai2html|banner|breadcrumbs|combx|comment|community|cover-wrap|disqus|extra|footer|gdpr|header|legends|menu|related|remark|replies|rss|shoutbox|sidebar|skyscraper|social|sponsor|supplemental|ad-break|agegate|pagination|pager|popup|yom-remote/i;
    var okMaybeItsACandidate =
      /and|article|body|column|content|main|shadow/i;

    function isVisible(node) {
      var style = node.getAttribute("style") || "";
      if (/display\s*:\s*none/i.test(style)) {
        return false;
      }
      if (node.hasAttribute("hidden")) {
        return false;
      }
      if (node.getAttribute("aria-hidden") === "true") {
        return false;
      }
      return true;
    }

    function isInListItem(node) {
      var parent = node.parentNode;
      return !!(parent && parent.localName === "li");
    }

    function hasDirectBrChild(node) {
      var children = node.childNodes || [];
      for (var i = 0; i < children.length; i++) {
        if (children[i].localName === "br") {
          return true;
        }
      }
      return false;
    }

    var score = 0;

    function checkNode(node) {
      if (!node || !node.localName) {
        return false;
      }
      var tag = node.localName;
      var isCandidate = (tag === "p" || tag === "pre" || tag === "article" ||
                         (tag === "div" && hasDirectBrChild(node)));
      if (!isCandidate || !isVisible(node)) {
        return false;
      }
      if (tag === "p" && isInListItem(node)) {
        return false;
      }

      var matchString = (node.className || "") + " " + (node.id || "");
      if (unlikelyCandidates.test(matchString) &&
          !okMaybeItsACandidate.test(matchString)) {
        return false;
      }

      var text = (node.textContent || "").replace(/^\s+|\s+$/g, "");
      if (text.length < minContentLength) {
        return false;
      }
      score += Math.sqrt(text.length - minContentLength);
      return score > minScore;
    }

    function walk(node) {
      var children = node.children || [];
      for (var i = 0; i < children.length; i++) {
        var child = children[i];
        if (checkNode(child) || walk(child)) {
          return true;
        }
      }
      return false;
    }

    return walk(root);
  }

  function __wtread_is_probably_readerable(html, url, optionsJson) {
    var options = JSON.parse(optionsJson || "{}");
    return withDepthFallback(html, url, function (doc) {
      return isProbablyReaderableDocument(doc, options);
    });
  }

  global.__wtread_extract = __wtread_extract;
  global.__wtread_is_probably_readerable = __wtread_is_probably_readerable;
})(this);
