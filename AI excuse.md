Part of this project was built with AI.
Percentage of AI code is around 40-50%, which is a lot, and there is no excuse that can ovecome that.

I started this project to help me understand more of ESP32, and to learn more of C/C++.
While building the basics of Espirit, I asked that ai for help in udesrtanding on how to add a feature i wanted to add. It all was just sking for help, until when I accidentaly deleted every file I had, because I wanted to delete the ugly green git color. unfortunately, i didn't have perfect memory, so that ai rebuilt every file that i missed, from what that ai remembered.
All of the consequitive work was made on top of those remaked scripts, and almost none of that code remained because of issues which I had to resolve rewriting everything for the thing to just start loading up again.

Addition: I had some issues when adding images;
When i first added the image loading things, it worked, and i forgot images for some time. until I was testing everything again, when loading larger images crashed.
That issue started a chain of discoveries, where inevitably found out that PSRAM couldn't even initialize(where image loading mechanism falled back to heap, which was enough for small assets), which when I finnaly had given up and handed it over to that ai, ai also tried very hardly resolving it, but PSRAM clearly wasn't the optimal task for that ai, so we both just tried random solutions for a long time.
(But it was worth it, now you can load really large images)

I am very sorry for using AI in this,
but atleast it finally works?