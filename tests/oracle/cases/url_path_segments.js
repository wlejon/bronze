// A URL's path segment by segment: a directory keeps its last slash, so a
// relative link resolves inside it.
const show = (link, base) => console.log(link, "->", new URL(link, base).href);
show("https://a.test/dir/");
show("https://a.test/dir");
show("https://a.test/");
show("https://a.test/a//b//");
show("https://a.test/a/./b/../c/");
show("https://a.test/a/b/..");
show("https://a.test/a/b/.");
show("https://a.test/../../x");
show("https://a.test/a/%2e%2E/b/%2e");
show("https://a.test/.../x");
show("page.html", "https://a.test/dir/");
show("page.html", "https://a.test/dir");
show("../up/", "https://a.test/dir/sub/");
show("./", "https://a.test/dir/file");
show("..", "https://a.test/dir/sub/file");
show("/root/", "https://a.test/dir/");
const u = new URL("https://a.test/");
u.pathname = "/set/";
console.log(u.pathname, new URL("x", u).href);
