
import java.io.IOException;

import javax.servlet.ServletException;
import javax.servlet.annotation.WebServlet;
import javax.servlet.http.HttpServlet;
import javax.servlet.http.HttpServletRequest;
import javax.servlet.http.HttpServletResponse;

@WebServlet("/")
public class app extends HttpServlet
{
    @Override
    public void doGet(HttpServletRequest request, HttpServletResponse response)
        throws IOException, ServletException
    {
        getServletContext().log("ASCII text, end");
        getServletContext().log("Текст не из ASCII, конец");

        /* The server logs the user name only. */
        request.login("user-name", "second-argument");

        /* A link can hold a value that is not for the log. */
        response.encodeURL("/link?value=first");
        response.encodeRedirectURL("/link?value=second");
        response.sendRedirect("/link?value=not valid");

        /* The server logs this call with its argument. */
        request.isUserInRole("роль, конец");
    }
}
